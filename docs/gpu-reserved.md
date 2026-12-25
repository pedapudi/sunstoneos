# Boot-owned GPU firmware memory

The native GPU memory constructor (`platform/a733/gpu_reserved.c`, `include/a733_gpu_reserved.h`) reserves write-back memory for PowerVR firmware code, private data, and the MIPS page table, and reserves non-cacheable memory for the 19 shared firmware control and queue resources. It initializes the native firmware-memory adapter (`a733_gpu_memory_init`), populates firmware state (`pvr_fw_state_prepare`) and MIPS boot tables (`pvr_mips_prepare`), verifies CPU page translations, and returns a populated `struct pvr_gpu_service_config`. This constructor runs in every integrated OS image with `SUNSTONE_GPU=ON` (`apps/os/gpu.c`) and backs all board-demonstrated compute, replay, and Vulkan runs ([GPU status](status/gpu.md)).

The constructor parses the pinned [firmware image](gpu.md) to verify its container format and exact allocation sizes (`102,400` bytes code and `20,480` bytes data). It does not compute a cryptographic digest at runtime because the CMake build checks the pinned firmware SHA-256 before embedding it. Session storage, firmware bytes, and physical page lists stay private and immutable for the lifetime of the service.

## Pool sources in standalone and integrated OS builds

`platform/a733/gpu_reserved.c` provides two entry points that differ only in where the two `device_memory_pool` parents come from.

- **Integrated OS (`a733_gpu_reserved_prepare_pools`).** `apps/os/gpu.c` allocates one write-back pool (`A733_GPU_RESERVED_WB_BYTES`) and one Normal non-cacheable pool (`A733_GPU_RESERVED_NC_BYTES + a733_gpu_queue_uncached_bytes()`) from the OS memory ledger via `os_device_pool_init`, constraining physical addresses below `4 GiB` (`1ULL << 32`, the qualified firmware backing width), and passes both pools explicitly before starting the FreeRTOS scheduler.
- **Standalone linker pools (`a733_gpu_reserved_prepare`).** Passing null pools falls back to `a733_memory_reservations_init()` ([write-back pool](memory-reservations.md)) and `a733_memory_uncached_init()` (`platform/a733/memory_uncached.c`). In [platform/a733/link.ld](../platform/a733/link.ld), setting `__uncached_pool_size=2097152` reserves an optional 2 MiB non-cacheable block at `0x41c00000..0x41dfffff` inside the 15 MiB image reservation. [a733_memory_boot.h](../include/a733_memory_boot.h) marks that block Normal non-cacheable before enabling the memory management unit (MMU) and data cache, refusing any call after the MMU or cache is active, while neighboring regions stay write-back and `memory_uncached.c` verifies every page with AArch64 address-translation (`AT`) instructions.

## Complete parent allocations stay reserved

The firmware constructor acquires two contiguous parent leases and marks both `DEVICE_MEMORY_DEVICE` before writing firmware structures.

- **Write-back parent (`A733_GPU_RESERVED_WB_BYTES`, 34 pages / 136 KiB).** Holds `100 KiB` (`102,400` bytes) of firmware code, `20 KiB` (`20,480` bytes) of firmware data, and `16 KiB` (`16,384` bytes) for the MIPS page table.
- **Non-cacheable parent (`A733_GPU_RESERVED_NC_BYTES`, 45 pages / 180 KiB).** Holds all 19 shared firmware resources sized by `pvr_fw_state_layout`.

Child descriptors partition both parents with no gaps or overlaps and populate per-page physical address arrays. `a733_gpu_reserved_prepare_pools` also configures `struct pvr_fw_state_config` with `PVR_FW_A733_BVNC`, the requested clock rate (later updated by `gpu_backend.c` to `A733_GPU_CORE_HZ` or the selected performance rate), 1 cluster, `16 KiB` system-level cache (SLC), `active_pm_latency_ms` (`SUNSTONE_GPU_APM_LATENCY_MS`, default `10 ms`), and `config_flags` (`SUNSTONE_GPU_FW_CONFIG_FLAGS`, default `0`).

If acquiring the second parent or preparing firmware state fails, `failed()` calls `device_memory_retain` on every acquired parent and marks `memory.phase = A733_GPU_MEMORY_FAILED`. Neither child release nor parent teardown exists, so parent reservations remain pinned for the life of the boot even after a later service fault.

Call the constructor once before the FreeRTOS scheduler starts (`taskSCHEDULER_NOT_STARTED`). `private_image()` verifies through AArch64 translation checks that both the `struct a733_gpu_reserved` state and the embedded firmware image lie in Normal write-back identity-mapped memory before `__device_pool_start` (`>= 0x41000000`) and do not alias either pool. Pass the returned `pvr_gpu_service_config` and embedded `a733_gpu_memory` to `a733_gpu_backend_bind` and `pvr_gpu_service_init`.

## Related compute and graphics memory constructors

This constructor supplies only the fixed firmware allocations and boot MIPS page table. Higher GPU layers extend it as follows.

- **Compute queue (`platform/a733/gpu_queue.c`).** Reserves the primary raw compute context's uncached record from the same non-cacheable pool and acquires write-back payloads, page tables, and secondary raw contexts from the OS memory ledger (`umem`).
- **Firmware heap (`drivers/gpu/pvr_fw_heap.c`).** Dynamically maps additional firmware contexts, Hardware Render Target (HWRT) datasets, free lists, and synchronization words into unused entries of the 16 KiB MIPS page table for both replay (`platform/a733/gpu_render.c`) and Vulkan (`platform/a733/gpu_vulkan.c`).

## Retained standalone check evidence

The standalone linker-reservation and boot-mapping emulator test suite (base image SHA-256 `7c03ba96e9996a5ecf4915f9cde9d53d74984cb04417ba5485f0b8baace3cfba`, artifacts in `~/.cache/sunstoneos/evidence/gpu-reserved-20261016/`) has been removed from the active suite, and its recorded results remain in [gpu-reserved.jsonl](evidence/gpu-reserved.jsonl). In the integrated OS, `a733_gpu_reserved_prepare_pools` is exercised on every GPU boot across host models (`gpu-memory-model`) and physical board runs ([GPU status](status/gpu.md)).
