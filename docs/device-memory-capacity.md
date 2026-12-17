# Device memory pools

A device memory pool gives out page-aligned extents of one physical range that
drivers hand to devices. This document describes how a pool is mapped and
checked at boot and how it places, retains and reuses extents
([runtime/device_memory_pool.c](../runtime/device_memory_pool.c)). Where the
pools lie in the image is in
[cached device reservations](cached-device-reservations.md), and who owns a
lease is in [memory reservations](memory-reservations.md).

## One translation per block checks a pool before use

Core 0 prepares each linked pool once at EL1, before any other task can reach
it. It makes one write address translation per 2 MiB block of the pool: each
block must resolve to its identity address with the pool's memory attribute,
`0xff` for write-back and `0x44` for Non-cacheable memory. Write-back blocks
require inner shareability; Non-cacheable blocks accept outer or inner
shareability.

One translation stands for a whole block because every pool entry is a
level-2 block descriptor. The check below fixes that property by comparing
every EL1 level-1 and level-2 entry with the expected map, and it refuses a
table write outside the builder that could change a pool entry. The complete
EL1 map is in [memory protection](memory-protection.md).

## Allocation is first fit at the class alignment

Each pool has 32 allocation records and no per-page metadata. Acquire scans
for a free record, then tries at most 33 placements, each compared with the
32 records: at most 1,056 record comparisons. Placement is first fit.

Each pool has a class that sets the minimum alignment of its extents, after
the largest page of the device MMU that maps it. Acquire raises a smaller
caller alignment to that minimum:

- `dma32`: 2 MiB for requests of at least 2 MiB,
  64 KiB for requests of at least 64 KiB, otherwise 4 KiB. These are the
  GPU MMU page sizes, so a GPU mapping of an extent uses large pages.
  Only the checks initialize a pool of this class.
- A pool without a class, which the image's own pools and pools built inside a
  lease are, keeps the caller's alignment, at least 4 KiB.

Acquire, release and retain each run inside the kernel critical section,
which serializes every core; initialization runs before any other task can
reach the pool and takes no lock. No interrupt handler may call the ledger.
In a two-core QEMU check, a worst-case acquire with 31 occupied records holds
the critical section for 14,206 instructions, release for 31 and retain for
24. Release and retain on one core complete while the other core runs long
acquires.

Describe takes no lock, because drivers call it on every device access.
Acquire publishes a record's generation after its other fields, release
clears the generation first, and describe accepts a copy only when the
generation equals the lease's before and after it. It costs 92 instructions
and one `DMB`, against 71 instructions for the unordered read before; a locked
describe cost 633 instructions with five supervisor calls.

The ledger operations accept these changes and refuse every other one,
leaving the record unchanged:

| Operation | Accepted from | Result |
| --- | --- | --- |
| `device_memory_retain()` | CPU, DEVICE | RETAINED |
| `device_memory_retain()` | RETAINED | unchanged, success |
| `device_memory_release()` | CPU | FREE |

The holder changes its record between CPU and DEVICE, or to RETAINED, by
writing the `state` field that `device_memory_lookup()` returns, under its own
service lock. That write takes no ledger lock and no transition rule checks
it; a holder never writes FREE or any other field. Nothing in the ledger frees
a retained record, so a timeout or device failure never authorizes reuse,
provided holders do not overwrite RETAINED. Pool metadata records cooperative
ownership. Code that can write it, including EL0 code, can corrupt it,
because kernel data is writable at EL0 in this map.

Acquire also cleans recycled memory. Each write-back pool records a
watermark, the end of the highest page it has handed out. A page above it
has never been handed out and holds no dirty line. Acquire cleans the part
of the new extent below the watermark to the point of coherency, after the
critical section, so a line a previous holder left dirty cannot later
overwrite device output. A page below the watermark that was never handed
out, such as one in an alignment gap, is cleaned as well. The Non-cacheable
pool runs no clean. The clean uses EL1-only instructions, so acquire on a
write-back pool must run at EL1; every current caller programs a device and
therefore runs at EL1. The GPU compute, GPU graphics and UART DMA consumers
still zero and clean their whole fresh extent themselves, so on a recycled
extent the lines below the watermark are cleaned twice at admission.

Each device must enforce its own complete-span, alignment and address-width
constraints ([DMA address width](dma-address-width.md)).

## Checks

`checks/device-memory-capacity.py` runs a host check and a QEMU fixture.

The host check compares placement in a class-free pool with an independent
page-search oracle and covers alignment, fragmentation, finite records,
generation exhaustion and retained ownership. It then replays recorded
admission orders of device images in a `dma32` pool and in a pool with 4 KiB
alignment. The replay checks that every extent meets its class minimum, that no
request is newly refused, that each acquire makes at most 1,056 record
comparisons, and that closing and reopening an image's last session restores
the same free extents and cleans each recycled page once.

The QEMU fixture, `checks/device-memory-capacity-local.c`, links the table
builder with the OS's link script in three images: 2 MiB write-back and
uncached pools, a 64 KiB write-back pool alone, and both pools with the
read-only GPU output view. Each runs on one core with the DRAM decode check
passing and failing under an execution trace. It compares every EL1 and EL3
entry, checks EL1 and EL0 read and write translations of the text block, the
GPU output region, the DRAM blocks and the unmapped ranges, runs the boot
preparation of both pools and one getter call, and reacquires a written extent,
which runs the production clean at EL1 on the write-back pool.

The check also scans the sources for writes to the cached tables outside
their builder. With `--images DIR`, it reads the symbol table of every built
image under `DIR`: which decode check and pool stride definitions it links,
and every branch to a pool preparation. It fails when a linked preparation is
never called.

| Measurement | Value |
| --- | --- |
| Translations to prepare local pools, 2 MiB write-back and uncached | 3 (2 for a 2 MiB-aligned pool), once at boot |
| Record comparisons per acquire, worst replayed | 160; bound 1,056 |
| GPU MMU entries for the replayed extents in a `dma32` pool | 24 to 137 per image, against 354 to 4,568 with one entry per 4 KiB page |

The class alignment raises fragmentation. Before each allocation in the `dma32`
replay, the largest free extent is compared with the same order at 4 KiB
alignment. It is up to 1,056 pages (4.1 MiB) smaller for the high-profile
H.264 order and up to 390 pages (1.5 MiB) smaller for the GPU order. For the
others it is at most 14 pages smaller. The gaps stay available to smaller
extents. Two replays clean memory on first use, because a later small extent
fills an alignment gap below the watermark, and the coarse watermark treats
those never-used gap pages as possibly dirty.

A two-core QEMU image with the FreeRTOS SMP port and the real kernel critical
section measured the pool's critical sections; no host check reproduces the
run. Each acquire, release or retain adds a critical-section pair of 485
instructions with 5 supervisor calls, 27 `DSB` and 7 `ISB`. A local pool getter
call after preparation costs 5 instructions, one acquire load and no barrier.
The run also exercised 200,000 rounds of release and retain against long
acquires and 100,000 rounds of describing a released lease while its slot
changes owner and extent
([device-memory-capacity.jsonl](evidence/device-memory-capacity.jsonl)).

These results do not qualify coherence, device transactions or any cycle count
on the board. Every cycle budget in the
[design](designs/memory-architecture.md#qualified-figures) remains provisional
until the board runs listed there exist.

The GPU page sizes come from Mesa revision
`86c7176d2dd0065555521bf8c61f208bf53c75d6`,
`src/imagination/vulkan/pvr_arch_device.c` and `pvr_arch_job_render.c`.
