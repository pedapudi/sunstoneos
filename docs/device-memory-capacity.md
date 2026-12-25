# Device memory pools

**Status** — Implemented and verified by host and QEMU checks (`checks/device-memory-capacity.py`, `checks/memory-reservations.py`). OS images now allocate device memory from the [unified memory ledger](designs/unified-memory.md), while standalone and diagnostic images use this pool allocator.

A device memory pool ([runtime/device_memory_pool.c](../runtime/device_memory_pool.c), [include/device_memory_pool.h](../include/device_memory_pool.h)) hands out page-aligned extents of one fixed physical range with a single CPU cache attribute (Normal write-back or Normal non-cacheable). Each allocation returns a `device_memory_lease` carrying the pool pointer, owner, slot index and a monotonic 64-bit generation that never wraps into reuse. See [memory reservations](memory-reservations.md) for linker placement and [cached device reservations](cached-device-reservations.md) for eight-core boot rules.

## Boot preparation checks one translation per 2 MiB block

Core 0 prepares both optional local pools once at Exception Level 1 (EL1) before the scheduler starts by calling `a733_memory_local_prepare()` ([include/a733_memory_local.h](../include/a733_memory_local.h)) from `platform/a733/platform.c` or `platform/a733-smp-cached/continue.c`. Weak stubs report an absent pool when no pool source is linked. A refusal halts boot.

Each preparation (`a733_memory_reservations_prepare()` for write-back, `a733_memory_uncached_prepare()` for non-cacheable) runs through `a733_memory_prepare_once()` ([include/a733_memory_critical.h](../include/a733_memory_critical.h)). It validates identity translations outside any lock using `a733_memory_local_check()`, initializes the pool once inside the kernel critical section and publishes the pool pointer with a release store. Getters (`a733_memory_reservations_init()`, `a733_memory_uncached_init()`) execute one acquire load (5 instructions, zero barriers) and return `NULL` before preparation, after refusal or when unlinked.

- **Attributes checked.** Write-back pools require Normal write-back (`0xff`) and inner shareability. Non-cacheable pools require Normal non-cacheable (`0x44`) and outer or inner shareability. One write translation (`AT S1E1W`) proves read access as well.
- **2 MiB block stride.** Because `platform/a733-smp-cached/memory.c` and `platform/a733/platform.c` map image RAM exclusively with 2 MiB level-2 block descriptors, both define `a733_local_pool_stride` as 2 MiB. Checking the pool start and each following 2 MiB boundary verifies a 2 MiB pool in 2 or 3 translations. Other platforms fall back to the weak 4 KiB default and check every page.

## First-fit active-list allocation, locking and cache cleaning

`device_memory_pool_init_typed()` receives caller-supplied `device_memory_allocation` record storage (sized up to one record per backing page) and links active allocations in an address-ordered doubly-linked list (`p->active`), keeping freed slots on a free list (`p->available`). `device_memory_acquire_aligned()` walks `p->active` once in address order and places the request in the first aligned gap large enough to hold it.

- **Class alignment.** Pool class `DEVICE_MEMORY_CLASS_NONE` (used by all images) honors the caller's alignment (at least 4 KiB). `DEVICE_MEMORY_CLASS_DMA32` (used in capacity checks) raises alignment to 2 MiB for requests >= 2 MiB and 64 KiB for requests >= 64 KiB (originally modeled on Mesa `86c7176d` GPU page sizes, though erratum BRN 71317 caps A733 GPU pages at 256 KiB).
- **Serialization.** `acquire`, `release` and `retain` run inside `taskENTER_CRITICAL()` / `taskEXIT_CRITICAL()` (`include/a733_memory_critical.h`) and must never be called from an interrupt handler. Initialization runs before other tasks can reach the pool.
- **Lock-free describe.** Drivers call `device_memory_describe()` on hot paths without taking a lock. `acquire` stores `owner`, `first`, `pages` and `state` before publishing `generation` with a release store, and `release` clears `generation` with a release fence before clearing the other fields. `describe` loads `generation` with acquire order, copies the fields, issues an acquire fence and reloads `generation`, accepting the copy only if both loads match the lease.
- **State transitions and retention.** Only `CPU`-owned leases can be released, while `retain` succeeds from any held state (`CPU`, `DEVICE`, `RETAINED`) and permanently prevents reuse for the pool's lifetime. Holders switch between `CPU` and `DEVICE` (or `RETAINED`) by writing `device_memory_lookup()->state` under their own service lock. Metadata is cooperative and not isolated from EL1/EL0 writes to kernel data.
- **Clean watermark.** Each write-back pool tracks `clean_end`, the highest page index ever handed out. After leaving the critical section, `acquire` calls `aarch64_device_cache(AARCH64_CACHE_CLEAN)` at EL1 over any portion of the new extent below `clean_end` so stale dirty lines from prior holders cannot overwrite device output. Non-cacheable pools skip cleaning. If cleaning fails, `acquire` releases the slot and returns failure.

Each driver enforces its own address-width limits ([DMA address widths](dma-address-width.md)).

## Checks and measurements

`checks/device-memory-capacity.py` runs three checks without hardware.

- **Host oracle and replay (`checks/device-memory-capacity.c`).** Verifies first-fit placement against an independent page oracle (alignment, fragmentation, retention, generation exhaustion) and replays recorded device-image admission orders in `dma32` vs 4 KiB pools.
- **QEMU table and preparation fixture (`checks/device-memory-capacity-local.c`).** Links `memory.c` with `apps/os/link.ld` across three pool layouts (with/without uncached pool and `A733_GPU_OUTPUT_EL0_READ_ONLY`) with the decode check passing and failing, checking every EL1 and EL3 descriptor, EL1/EL0 translations, boot preparation and EL1 cache cleaning on reuse.
- **Source and ELF scans.** Rejects unauthorized writes to cached page tables outside `memory.c`, and with `--images DIR` verifies that every image linking a local pool calls its preparation function.

| Measurement | Value |
| --- | --- |
| Boot translations for 2 MiB write-back and uncached pools | 3 (2 when 2 MiB-aligned) |
| Lock-free `describe` cost (QEMU SMP) | 92 instructions, 1 `DMB` (vs 633 instructions locked) |
| Critical-section overhead (QEMU SMP) | 485 instructions, 5 `SVC`, 27 `DSB`, 7 `ISB` per pair |
| Local getter after preparation | 5 instructions, 1 load-acquire, 0 barriers |

Two-core QEMU SMP stress checks (200,000 release/retain rounds and 100,000 concurrent describe/reuse rounds) are recorded in [device-memory-capacity.jsonl](evidence/device-memory-capacity.jsonl). These host and emulator runs do not qualify physical cache coherence or board cycle counts ([memory architecture](designs/memory-architecture.md#qualified-figures)).
