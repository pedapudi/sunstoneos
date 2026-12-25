# GPU workload tables have native publication and reclamation

The native workload-memory adapter (`platform/a733/gpu_vm_memory.c`, `include/a733_gpu_vm_memory.h`) pairs the static [GPU page-table builder](gpu-vm.md) with AArch64 address-translation (`AT`) validation and per-page cache maintenance. It is **implemented, QEMU-tested (`gpu-vm-memory-model`), and board-demonstrated** in the OS compute queue (`platform/a733/gpu_queue.c`) and recorded-frame render path (`platform/a733/gpu_render.c`, see [GPU status](status/gpu.md)). Live Vulkan address spaces use the separate dynamic editor (`platform/a733/gpu_vulkan_space.c`) over the same underlying page-table format.

The caller supplies reserved table storage, an immutable array of strictly increasing 4 KiB physical page addresses, and an 8-byte-aligned 32-byte firmware memory-context record. Table pages must have writable, inner-shareable Normal write-back (Memory Attribute Indirection Register `MAIR 0xff`) CPU mappings. The firmware context record must lie within a single writable, shareable Normal non-cacheable (`MAIR 0x44`) page with no cacheable alias. Initialization verifies every page mapping against its declared physical address using AArch64 `AT` instructions.

This adapter requires Exception Level 1 (EL1) execution with the memory management unit (MMU) and data cache enabled and no stage-2 translation remapping. The CPU helper preserves `PAR_EL1` and interrupt masks across translation checks. Because hardware `AT` checks cannot detect allocator misuse or hidden virtual aliases, the platform must reserve RAM, pin mappings, and exclude conflicting allocations separately.

## Publication advances one table page per poll

`a733_gpu_vm_memory_init()` validates mappings and copies descriptors without writing memory or running cache maintenance, entering `A733_GPU_VM_MEMORY_OFFLINE`.

`a733_gpu_vm_memory_build()` accepts only `OFFLINE` state, rechecks CPU mappings, rejects any workload span overlapping the context record's entire physical page (in addition to `pvr_gpu_vm_build()`'s exclusion of table pages and 1 MiB / 2 MiB pages under BRN 71317), and populates the tables. Invalid mapping plans leave outputs and `OFFLINE` state unchanged, while a lost CPU mapping latches `A733_GPU_VM_MEMORY_FAILED`.

From `PREPARED`, `a733_gpu_vm_memory_publish_begin()` enters `PUBLISHING`, and each call to `a733_gpu_vm_memory_poll()` validates and cleans one 4 KiB table page to the Point of Coherency (PoC). The final poll verifies the uncached context mapping and executes a full-system barrier before returning `A733_GPU_VM_MEMORY_OK` in `PUBLISHED`. Only `PUBLISHED` permits attaching the tables to a firmware context.

The owner freezes all table pages during publication and device use, and the GPU must only read table pages. This adapter allocates no memory and does not run firmware [MMU-cache invalidation](gpu-flush.md) or enforce deadlines itself, leaving deadline enforcement between page steps to the service worker.

## Reclamation requires independent isolation

`a733_gpu_vm_memory_reclaim_begin()` starts from `PUBLISHED` only after another layer proves GPU access is stopped, transactions have drained, and the firmware context is detached. Each poll validates and invalidates one table page before returning to `OFFLINE`, leaving the uncached 32-byte firmware context untouched so firmware-written fields remain preserved for diagnosis.

Any mapping or cache-maintenance failure latches `A733_GPU_VM_MEMORY_FAILED`, retains every allocation, and blocks all later translation, cache, or shared-memory operations. There is no forced-release or restart call, and power-off alone never authorizes reclamation.

## Host emulator fixture and board execution

The [QEMU fixture](../checks/a733-gpu-vm-memory.c) (`gpu-vm-memory-model` target in `cmake/gpu-vm-memory.cmake`) runs at EL1t on the FreeRTOS symmetric multiprocessing (SMP) port. It rejects cached context memory, mismatched CPU/physical mappings, unmapped addresses, read-only tables, and workload spans aliasing the context page. It builds and publishes three table pages through the real builder, preserves a simulated firmware update to the context record across reclamation, rebuilds offline, injects a read-only fault mid-publication to verify retained cursor and backing, and checks terminal refusal on subsequent calls.

Build the emulator target when inputs change.

```sh
cmake --build "$HOME/.cache/sunstoneos/build/qemu-virt" --target gpu-vm-memory-model
```

Standalone baseline artifacts (including `1,980` bytes of AArch64 text/read-only data, zero writable static data, and a `96`-byte direct stack frame) are retained under `~/.cache/sunstoneos/evidence/gpu-vm-memory-20261016/`. On physical A733 hardware, `a733_gpu_vm_memory` publishes static workload page tables across all raw compute and Vulkan replay board runs ([GPU status](status/gpu.md)).
