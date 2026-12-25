# Design — unified memory allocator for CPU, GPU, NPU and DMA

**Status** — The unified memory ledger (`kernel/umem/umem.c`, `kernel/umem/umem_policy.c`, `include/umem.h`) and its OS integration (`apps/os/large.c`, `apps/os/memory.c`, `apps/os/owner-memory.h`) are **implemented and board-active**. OS images allocate application buffers (`ss_memory_acquire`), Newlib and FreeRTOS heaps, guarded stacks, bench volumes, NPU/GPU/DMA0/USB/SD device backing and dynamic non-cacheable chunks (`apps/nc-qualify`, port 3-1, `1797183530912073036-38c97390`) from one ledger. Five device families have passed board transfers above 4 GiB ([measured widths](#each-device-has-one-measured-width)). The proposed `ss_mem_*` handle SDK, dynamic per-application EL0 spaces and unified `umem_space_ops` backends for GPU/NPU/IOMMU remain **design proposals**.

See [application-memory-layout.md](application-memory-layout.md) for the current OS memory map and `ss_memory_acquire` API, [ledger-nc.md](ledger-nc.md) for dynamic non-cacheable conversion and USB backing, and [memory-protection.md](../memory-protection.md) for EL1 page-table permissions.

## Unified ledger architecture (`kernel/umem/umem.c`)

One treap-indexed ledger manages all admitted DRAM above the OS image (`0x4800_0000`–`0x7900_0000` and `0x8000_0000`–`0x3_3fe0_0000` in OS images today, reserving the top 2 MiB for the decode probe). Every bound is either a physical hardware limit or a runtime capacity limit, avoiding arbitrary fixed compile-time device windows.

- **4 KiB granularity and runtime metadata.** Extents are multiples of 4 KiB (the smallest page of CPU, GPU, NPU and IOMMU tables) and physically contiguous. The ledger carves 4 KiB metadata pages for its own treap cells from the high end of free write-back space (`checks/umem-ledger.c` used 5.4 MiB for 40,734 live buffers, with 80 steps p99 and 177 max for unconstrained allocation, 87 avg / 263 max for release).
- **Ordered index and placement.** A treap orders all extents by base address, while per-policy (write-back `UMEM_WB` and non-cacheable `UMEM_NC`), per-size-class free lists accelerate first-fit searches. Requests specify `bytes`, `align`, `phys_min`, `phys_max`, non-crossing `window`, `policy`, `device_mask`, `owner` and `flags` (`UMEM_AT`, `UMEM_REUSE`, `UMEM_NO_CONVERT`, `UMEM_RAW`, `UMEM_CPU_ONLY`). Requests >= 1 GiB prefer 1 GiB boundaries.
- **Buffer state and lock-free describe.** Each live extent records `base`, `bytes`, `owner`, `policy`, `state` (`UMEM_CPU`, `UMEM_DEVICE`, `UMEM_RETAINED`), dirty flags, monotonic `generation` and active space mappings (`maps`). `umem_describe()` reads extent metadata lock-free via generation checks. `umem_free()` refuses (`UMEM_BUSY`) while any device mapping, CPU hold or in-progress preparation exists.
- **Zeroing and cache preparation.** Unless `UMEM_RAW` or same-owner `UMEM_REUSE` is set, `umem_prepare_step()` zeroes new extents outside the ledger lock using `DC ZVA` when `DCZID_EL0` permits it. Write-back extents eligible for device access are cleaned after zeroing or reuse of dirty space. `UMEM_CPU_ONLY` skips device cleaning and blocks device mappings.
- **Dynamic cache-policy conversion (`kernel/umem/umem_policy.c`).** Every mapping of a physical page shares one cache attribute (`WB` or `NC`), tracked per 2 MiB chunk (`6,144` bytes for 12 GiB). When an `NC` request needs a free `WB` chunk, the ledger reserves the wholly free chunk under its lock, releases the lock (avoiding ~105 µs critical-section holds) and calls `umem_policy_convert()`. The converter validates every registered level-2 descriptor's address and old attribute, switches all descriptors via break-before-make (`clear valid`, `DSB ISH`, `TLBI VAAE1IS`, `DSB ISH`, `ISB`, `write new attribute`, `DSB ISH`, `ISB`) and then runs `DC CIVAC` over the 2 MiB block when converting `WB` to `NC` (after no write-back mapping remains so no core can speculatively refill a line, rolling back the attribute if maintenance fails).
- **Concurrency.** Allocation, free and chunk reservation serialize under the kernel critical section (`apps/os/large.c`). Policy conversion and mapping callbacks run with the extent pinned and the lock released. Interrupt handlers never call the ledger.

## Device owners

OS device owners (NPU runtime, audio capture, DMA0 copies, USB host, SD0, Crypto Engine, GPU firmware/queues, network rings) allocate kernel-owned memory at startup or open through [apps/os/owner-memory.h](../../apps/os/owner-memory.h).

| Helper or attribute | Behavior |
| --- | --- |
| `os_owner_memory(bytes, align, attrs)` | Allocates zeroed page-rounded kernel memory (`OS_MEMORY_CACHED` for WB, `OS_MEMORY_DEVICE` for NC) |
| `os_owner_memory_below(..., limit)` | Adds an exclusive physical address limit (`A733_DMA0_DESCRIPTOR_LIMIT`, 4 GiB for USB/NVMe, 2^34 for SD0) |
| `os_owner_private_memory_release(ptr)` | Returns a private kernel extent after all DMA references and mappings have retired |
| `os_memory_held_acquire` / `os_memory_device_acquire` | Allocates application-accessible buffers held by a device class until `os_memory_held_release` (`ss_memory_release` refuses them) |

Because all OS tasks currently run at EL1 in one identity table, applications access owner buffers directly wherever an owner hands them a pointer. Standalone and diagnostic images without the OS ledger keep static linker reservations ([memory reservations](../memory-reservations.md)).

## Each device has one measured width

`device_width[]` in `kernel/umem/umem.c` centralizes every master's physical address limit, taking the minimum across a request's `device_mask`. DRAM ends at `0x3_4000_0000` (below 2^34), so any master with width >= 2^34 can reach all installed DRAM.

Board qualification images built with `SUNSTONE_UMEM_TEST_WINDOW=BASE:END` placed eligible device memory in `0x1_d000_0000`–`0x2_0000_0000` (bit 32), `0x2_c000_0000`–`0x3_0000_0000` (bit 33) and `0x3_0000_0000`–`0x3_2000_0000` (both bits), checking low-32-bit guard aliases on single-bit runs and comparing every output against host references (see [unified-memory.jsonl](../evidence/unified-memory.jsonl)).

| Device | Hardware source width | Ledger limit | Board runs above 4 GiB (port 3-1) |
| --- | --- | --- | --- |
| NPU (tensors, commands, MMU tables) | 2^40 (`vip_drv_mmu.c`, tables in one 4 GiB window) | 2^40 | Bit 32 `1797223490010416572-25c37b4b`, bit 33 `1797224290680136946-06deeaaa`, both `1793753010853111400-91014eb3` (768 jobs at `0x3_0000_0000`) and `1797229136034569685-8c043b82` (`0x3_2000_0000`) |
| GPU data | 2^36 (firmware feature record) | 2^36 | Matrix multiply and convolution (`GEMM`, conv) — bit 32 `1797223626441415430-a98f65ad`, bit 33 `1797223938614905325-c79b2ae1`, both `1797229145691496559-97fa9cbc` |
| GPU firmware objects | 2^36 | 4 GiB (`pvr_fw_heap.c`) | Unqualified above 4 GiB (firmware failure requires watchdog recovery) |
| IOMMU masters (DE0, G2D, DI301, codecs, CSI, ISP) | 2^34 (entry bits 9:8), camera IOVA < 4 GiB | 2^34 | G2D — bit 32 `1797223855996009822-34141385`, bit 33 `1797223953634973270-bf2fda27`, both `1797229155705959582-6f3c1d1e` |
| DMA0 data | 2^35 (param bits 13:11, 17:15) | 2^35 | All-services copies — bit 32 `1797223490010416572-25c37b4b`, bit 33 `1797224290680136946-06deeaaa`, both `1797229136034569685-8c043b82` |
| DMA0 descriptors | `0xffff_f800` (end-of-chain marker) | `0xffff_f800` | Below 4 GiB by hardware encoding |
| SD0 (SMHC IDMAC) | 2^34 (word address >> 2 in 32 bits) | 2^34 | Sectors 16..511 SHA-256 — bit 32 `1797224207457173475-5a7dd8cb`, bit 33 `1797224217474863555-438b7a64`, both `1797229165725479269-2055849f` |
| Crypto Engine (CE) | 2^40 (`drivers/crypto/a733_ce.c`) | 2^40 | Open (entropy has no fixed reference) |
| xHCI (USB3) | 2^64 if `HCCPARAMS1.AC64 == 1`, else 4 GiB | 4 GiB | Open (`AC64` unread without an attached device) |
| PCIe endpoint DMA (NVMe) | Unpublished root-port inbound width | 4 GiB | Open (requires an attached NVMe endpoint) |

## Hardware bounds that stay fixed

Every software cap is intended to be computed at runtime from hardware limits and workload declarations, leaving only these hardware-fixed constraints.

| Hardware block | Fixed constraint | Source |
| --- | --- | --- |
| DRAM | Physical `0x4000_0000`, 12,288 MiB (`0x7900_0000`–`0x8000_0000` excluded until measured) | `boot0` training, TF-A `sunxi_mmap.h`, board March C- |
| OS boot layout | Core image, monitor and boot tables in `0x4000_0000`–`0x4220_0000`. FEL and card loaders address below 4 GiB | Boot chain and ELF/FEL formats |
| CPU MMU | 4 KiB granule, 39-bit virtual address (VA), 64-byte cache line, hardware Address Space Identifier (ASID) width | Arm ARM D8, `CTR_EL0`, `ID_AA64MMFR0_EL1` |
| NPU MMU | 32-bit device VA (low 1 MiB and `0x40_0000`–`0x48_0000` SRAM unmapped), 40-bit physical address (PA), 256 × 16 MiB entries (4/64 KiB, 1/16 MiB pages), tables in one 4 GiB window, max fetch 524,280 B | Vendor `vip_drv_mmu.c`, `vipdMAX_CMD_SIZE` |
| GPU MMU | 40-bit VA (4 GiB Program Data Sequencer / Unified Shading Cluster, 128 GiB general heap), 36-bit PA (`0x1fc0_0000`–`0x1fc0_4000` excluded), 4/16/64/256 KiB pages (1/2 MiB excluded by erratum BRN 71317) | Firmware feature record, `rgxinit.c` |
| System IOMMU | Two banks, 4,096-entry 16 KiB directory, 4 KiB leaf pages, 34-bit PA and IOVA | Vendor `sunxi-iommu-*`, manual p. 406 |
| DMA0, SD0, CE, xHCI, PCIe | Per-master widths above | Hardware manuals and vendor drivers |

## Cache coherence rules

All CPU cores are inner-shareable coherent with each other, while every peripheral master is treated as non-coherent (no board measurement shows hardware I/O snooping).

- **Write-back (`WB`) handoffs (`umem_handoff`).** CPU-to-device cleans written 64-byte lines. Device-to-CPU issues `DMB OSHLD` then cleans and invalidates written lines. Device-to-device needs no CPU maintenance.
- **Non-cacheable (`NC`) buffers.** Used for descriptor rings, firmware queues, scanout buffers and polled device outputs. Requires `DMB OSHST` before doorbells and `DMB OSHLD` after completion, with zero cache operations.

## Kernel API (implemented) vs proposed application handle SDK

Services call the implemented kernel interface in [`include/umem.h`](../../include/umem.h) (`umem_alloc`, `umem_prepare_step`, `umem_free`, `umem_describe`, `umem_handoff`, `umem_map`, `umem_unmap`, `umem_trim`, `umem_largest`, `umem_extent_lookup`).

Applications currently call `ss_memory_acquire` and `ss_memory_release` ([include/sunstone_app.h](../../include/sunstone_app.h)). A future handle-based SDK (`ss_mem_alloc`, `ss_mem_wait`, `ss_mem_map`, `ss_mem_unmap`, `ss_mem_sync`, `ss_mem_grant`, `ss_mem_free`, `ss_mem_info`) is **proposed only** to support multi-application EL0 isolation, shared buffers across peers and zero-copy handle binding into NPU/GPU/DMA queues (`umem_space_ops` per CPU space, GPU context, NPU directory and IOMMU bank).

## Limitations and open hardware questions

Buffers are physically contiguous (so long-running fragmentation can refuse large allocations), masters in one IOMMU bank share a directory (isolated by mapping lifetime only), the OS image has no per-application memory quota, and EL1 tasks share one trust domain.

Open hardware measurements remaining from the unified-memory plan are listed below.

1. **GPU firmware objects above 4 GiB.** Requires a dedicated watchdog-recoverable run because MIPS firmware remap failure resets via WDT0.
2. **Untested masters above 4 GiB.** Read xHCI `HCCPARAMS1.AC64` with a device attached, measure PCIe inbound width with an NVMe drive, and test Crypto Engine and camera DMA above 4 GiB.
3. **Live device table updates.** Measure NPU page-directory switching between applications, [GPU translation-cache invalidation](../gpu-flush.md) on a live context and IOMMU range invalidation under concurrent masters.
4. **Hardware I/O coherence.** Run an uncleaned `WB` probe with DMA0, NPU and GPU (including `PVR_GPU_VM_COHERENT`) to check whether any master snoops CPU caches.
5. **Maintenance timing and the `0x7900_0000`–`0x8000_0000` hole.** Measure 64 KiB / 1 GiB cache-clean cycles and `DC ZVA` throughput on A55 and A76 cores, locate any `boot0` secure region in the 112 MiB hole, and verify `SCTLR_EL1.UCI` if EL0 cache maintenance is ever needed.
