# Linker-owned device memory and DMA allocations

The single-core A733 image can reserve a dedicated pool for device buffers.
The linker places it after code, data, page tables, stacks and the application
heap, within the existing image reservation at `0x41000000..0x41efffff`.
The allocator and DMA ownership adapter are **implemented**. Physical RAM,
cache visibility and device completion remain unqualified.

This document assumes familiarity with virtual memory and device drivers.
A lease identifies one allocation through its pool, owner, slot and generation.
The generation changes whenever an allocation slot is reused.

## The linker fixes the complete pool extent

The compact profile takes `__device_pool_size` in multiples of 4 KiB.
For example, `-Wl,--defsym=__device_pool_size=65536` reserves 64 KiB of backing.
Without a size declaration, the linker reserves no backing or records.
It refuses partial pages, a pool that would leave the image's RAM reservation
(below `0x41f00000` in the cached SMP image, `platform/a733-smp-cached/link.ld`)
and a pool that would overlap an uncached mapping.

The `.device_pool` section reserves memory without adding upload bytes.
For the compact profile, it places one lease record per backing page
before the first page of backing. The allocator initializes a record
before publishing it. Both records and backing lie outside BSS clearing
and the general heap.
Acquisition returns uninitialized bytes; the CPU owner must initialize every
byte a device may read before submitting work. Drivers maintain caches over the
complete rounded allocation, including unused padding.

The [native preparation](../platform/a733/memory_reservations.c),
`a733_memory_reservations_prepare()`, derives CPU and physical addresses from
the linker symbols and requires identity translation, Normal write-back
memory and inner shareability. In images whose tables come from the cached
table builder (`platform/a733-smp-cached/memory.c`) or from
`platform/a733/platform.c`, which both map image RAM with 2 MiB level-2 block
descriptors, it makes one write address translation per 2 MiB block that
holds a pool byte: two translations for an unaligned 2 MiB pool. Each of
those files defines the link-time stride `a733_local_pool_stride` as 2 MiB.
Other images link the weak default of 4096 and make one write translation per
pool page: 512 for a 2 MiB pool. The optional
uncached pool has its own preparation, `a733_memory_uncached_prepare()`, with
the same stride and one write translation per block or page. Preparation
performs no writes to pool backing and no peripheral MMIO. It returns 1 when
the pool is ready or the image links none, and 0 after a refusal, which it
keeps.

The boot calls both preparations once through `a733_memory_local_prepare()`
(`include/a733_memory_local.h`) on core 0 at EL1, after the tables are
installed and before the scheduler starts: `platform_init()` of
`platform/a733/platform.c` in single-core images, and the core-0 path of
`platform/a733-smp-cached/continue.c` in cached multicore images. A refusal
stops the boot. Weak definitions in that header stand for an unlinked pool
source, so images without pools link unchanged. A preparation checks the
translations outside any lock and initializes the pool inside the kernel
critical section, then publishes the pool pointer with a release store. Each
getter makes one acquire load of that pointer and returns NULL before
preparation, after a refusal and when the image links no pool. A later
preparation call returns the kept result after one acquire load.

The pool excludes image code, driver state, translation tables, monitor state,
exception stacks and heap allocations by construction. It also remains below
the retained result block at `0x42000000`, mimus models at `0x43000000` and
`0x43800000`, recorded input at `0x44000000`, and recognition arena at
`0x46000000`. Boot SRAM firmware and FEL storage lie outside this DRAM range.
The pool does not use the reported 12 GiB capacity to infer more available RAM.
Its image layout still needs physical qualification after independent recovery.

The large NPU graph profile has a fixed exception: its write-back pool occupies
`0x41600000..0x41a00000`, entirely within existing image mappings. Both EL3 table
preparation and the EL1 allocator require that exact interval. Selecting
`SUNSTONE_NPU_LARGE_GRAPH` also requires the retained single-core IRQ runtime;
finite return and the extended-memory profile are incompatible. Existing mapping,
heap exclusion and optional uncached-pool checks still apply.

The shared checks are implemented and compile for AArch64. Default-profile
executable object sections match the earlier NPU image's objects byte for byte.
The graph candidate's linked staging and pool intervals now pass inspection.
Its actual EL3 table builder produces identity mappings with write-back attributes
for every staging and pool page in both translation regimes. The check restricts
writes to the five table pages and the monitor stack. System-register inputs are
modeled; this does not establish physical translation or cache visibility.
Evidence: `npu-large-memory-20261019/linked-table-result.json`; the unchanged
default-profile comparison remains in `compile-results-fixed.json`. Final graph
integration must also preserve the native allocator and device-mapping evidence.

Link ownership describes this image's allocations. It does not prove that a
remote processor or inherited firmware has stopped accessing the same RAM.
All such users must be excluded before native device use. The platform must
also keep CPU mappings pinned and prevent additional cacheable or uncached
aliases. The current image uses cooperative privileged ownership; it does not
isolate allocations from arbitrary privileged writes or all ordinary task access.

## Allocations retain full pages through device ownership

The [pool implementation](../runtime/device_memory_pool.c) takes
record storage and backing as separate inputs. A linked pool provisions
one record per backing page, since every lease takes at least one page.
A private pool whose owner declares a smaller maximum can provision one
record per simultaneous lease. Acquire rounds sizes up to whole pages
and uses the active extents in address order to find the first free span.
It returns the CPU address, physical address and complete byte extent.

Acquire, release and retain each run inside the kernel critical section,
which serializes every core, and none may be called from an interrupt handler.
Describe takes no lock: acquire publishes a slot's generation after its other
fields, release clears the generation first, and describe accepts a copy only
when the generation equals the lease's before and after it. The owner
initializes the pool once, before any other task can reach it, and never
resets its state to reclaim memory. One task at a time holds a lease, changes
its state and maintains its cache lines; handing a lease to another task needs
an ordering event such as task creation or a queue message. A lease from
another pool, owner or generation is refused. Exhausting the 64-bit generation
counter prevents further allocation; generations never wrap into reuse.
Output metadata cannot overlap the pool or allocator state.

The holder still changes its allocation between CPU-owned and device-owned,
or to retained, by writing the `state` field that `device_memory_lookup()`
returns. That write takes no ledger lock: the holder serializes it under its
own service lock, and no transition rule checks it. A holder never writes the
free state or any other field. A locked state change with a transition table
replaces these writes in a later merge, when the holders move onto it.

A CPU-owned allocation may be released. A device-owned or retained allocation
cannot be released through the allocator API, and retain succeeds from every
held state. Retention is permanent for this pool lifetime: nothing in the
ledger frees a retained allocation, and holders must not write another state
over it. Timeout, a changed controller pointer or a device failure does not
authorize reuse.

The native pool uses write-back mappings. Acquire cleans the part of an extent
that an earlier holder can have left dirty, the pages below the pool's
watermark of the highest page ever handed out, before returning it. That
clean uses EL1-only instructions, so acquire on a write-back pool must run at
EL1. A pool initialized as Non-cacheable runs no clean. The [GPU firmware constructor](gpu-reserved.md)
adds a separate optional uncached linker block with attributes established before
MMU/cache enable. Both pools remain disjoint inside the existing image reservation.
[NPU convolution](npu-reserved.md) binds one complete session to the write-back pool.
IOMMU tables, camera frames and video buffers still need concrete consumer
bindings and device-address policies. Cached multicore builds use their own
linker geometry, with separate admission for extended device-memory reservations.

## DMA users bind through the pool session

DMA images do not lease individual pool allocations around each transfer. The
[DMA pool session](dma-pool-session.md) takes one parent allocation from this pool
for its lifetime, keeps it device-owned, and registers a fixed catalogue of
descriptor and payload regions with the [DMA service](dma-service.md). The native
DMA memory policy admits only those regions, each for its own role. The service
then holds every registered buffer from submission until verified drain and an
explicit REAP. Physical reuse still depends on the DMA controller's completion
contract, which software checks do not qualify.

## Focused validation

The host check runs the allocator against modeled backing storage under
AddressSanitizer and UndefinedBehaviorSanitizer. It checks complete page
extents, stale and cross-pool leases, retained allocations, allocation and
generation exhaustion, retain and release from every held state, describe
without a lock, and the clean watermark on write-back and Non-cacheable pools.
A traced build of the pool confirms that every critical-section entry has its
exit. A second host build links both local preparations with modeled
translations at fixed linker addresses. The getters return NULL and translate
nothing before preparation. With an unaligned 2 MiB write-back pool and the
uncached pool, preparation makes 1,024 translations per page and 3 per block;
with a 2 MiB-aligned pool it makes 2 per block; with the large NPU graph pool
it makes 1,536 per page and 3 per block. A faulting block refuses its pool,
the boot preparation reports the refusal, and later calls make no further
translation. Native AArch64 compilation
covers the allocator, both preparations and the translation helper as a
one-thread fixture, and confirms that the allocator does not compile for
AArch64 without the kernel headers unless a fixture asks for that. The link mode
compares allocated sections, bytes, existing symbol addresses and
load-segment extents with the previous linker script when no pool is
requested, and checks the explicit pool's placement and linker refusal cases.

Evidence is under `~/.cache/sunstoneos/evidence/memory-architecture-20261022/`.
An earlier relink of the real mimus image with the default pool size kept every
allocated section byte, existing symbol and load-segment extent; that
comparison is in
`~/.cache/sunstoneos/evidence/memory-reservations-20261016/native-links/result.json`.
No physical memory or device access ran in these checks.

Run only the mode affected by a later change:

```sh
~/.cache/sunstoneos/venv/bin/python checks/memory-reservations.py \
  --mode all --output ~/.cache/sunstoneos/evidence/memory-reservations-local
```

The runner accepts `host`, `native`, `link` and the focused `capacity` mode separately and refuses to overwrite
an evidence directory. It saves source inputs before execution, the executed
host binary identity, commands, native objects and result records.
