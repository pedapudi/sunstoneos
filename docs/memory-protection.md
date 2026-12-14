# EL1 memory map and protection

This document describes the stage-1 translation tables that the cached table
builder, `platform/a733-smp-cached/memory.c`, installs at EL1. The integrated
OS image, the other cached multicore images and the cached single-core images
use it. For each range the document gives what the entry maps and which
exception level can use it. Readers are assumed to know AArch64 stage-1
translation and the FreeRTOS SMP port. Both layouts are implemented and
checked with the DRAM decode check passing and failing. The application
image area is qualified on the board for card boot and for applications
that acquire memory from the ledger
([application memory design](designs/application-memory-layout.md#application-image-area)).

## In the OS image the application and the OS are one trust domain

Every task of the OS image, the application's and the OS's, runs at EL1 in the
kernel's one translation table (`apps/os/start.c`,
`board_application_task_privileged`). There is no per-application table, no
TTBR0 switch at a task switch and no ASID. An application task reads and writes
OS data as OS code does, and calls FreeRTOS and the OS directly, with no
supervisor call. A fault in an application task is a fault of the OS. A task
tag (`include/os_space.h`) still marks the application's tasks, for placement
only: the kernel runs a tagged task below the service tasks on a service core,
and gives a task created without an affinity the application's cores.

The map keeps the protections that catch bugs, and one that protects data
from the hardware:

- Text is read-only and executable; read-only data is read-only and
  execute-never; data, BSS, heap and every ledger extent are execute-never.
  No entry is both writable and executable (`checks/kernel-xn.py`).
- Every task stack the OS allocates has an unmapped guard page below it
  (`os_guarded_task_stack`, `os_large_application_stacks` in
  `apps/os/large.c`), so an overflow faults at the guard instead of writing the
  memory below.
- Write-back memory that the GPU writes is read-only to the CPU
  (`apps/os/large.c`, `space_map`). A CPU store would leave a dirty line whose
  later eviction writes over the GPU's output; the cache, not the trust model,
  makes this a rule. The ledger zeroes the extent and then clears the write
  permission of each 2 MiB block in every kernel table that maps it
  (`umem_policy_protect`). A permission-only change needs no break-before-make
  (Arm ARM D8.16.1); one `TLBI VAAE1IS` per block removes the old permission.
  The GPU's completion uses `DC CIVAC`, which needs read permission only.
  Non-cacheable memory has no lines, so the CPU and the GPU may both write it.

## EL1 maps 12,174 MiB of DRAM when the decode check passes

The EL0 column gives each descriptor's EL0 permission. It matters to the
cached diagnostic images, whose FreeRTOS tasks start at EL0 unless the image
selects EL1 and call kernel functions directly; no OS image task runs at EL0.
Kernel data, stacks and heap therefore stay readable and writable at EL0. MMIO
and the extended device pools are privileged. The local layout's pools lie
inside EL0 read-write data blocks.

| Physical range | Use | EL1 descriptor | EL0 access |
| --- | --- | --- | --- |
| `0x0`–`0x4000_0000` | MMIO | 1 GiB block, Device-nGnRnE, XN | none |
| `0x4000_0000`–`0x4100_0000` | boot0 and launcher | 2 MiB blocks, WB, XN | read-write |
| `0x4100_0000`–`T` | text; `T` = `0x4120_0000`, or in OS images the first block boundary after the linked text | 2 MiB blocks, WB, read-only | read-only, executable |
| `T`–`T + 0x20_0000` | OS images: read-only data and the boot record | one 2 MiB block, WB, read-only, XN | read-only |
| after that, to `0x4200_0000` | data, BSS, stacks, heap | WB, XN | read-write |
| `0x4200_0000`–`0x4220_0000` | secure monitor and tables | invalid | none |
| `0x4220_0000`–`0x4800_0000` | boot assets; recognizer models, input and arena | WB, XN | read-write |
| `0x4800_0000`–`0x7800_0000` | extended: pool `dma32`; local: no owner | 384 blocks, WB, XN | none |
| `0x7800_0000`–`0x7900_0000` | extended: pool `uncached`; local: no owner | extended: 8 blocks, Normal non-cacheable, XN; local: 8 blocks, WB, XN | none |
| `0x7900_0000`–`0x8000_0000` | no owner | invalid | none |
| Application span from `0x8000_0000` | application text, read-only data, data and BSS | 2 MiB blocks, WB, permissions below | permissions below |
| Remaining upper DRAM through `0x3_4000_0000` | ledger-managed memory | 2 MiB blocks (the ledger splits each slot's 1 GiB block for its policy and permission changes), WB, XN | none |

WB means Normal write-back write-allocate, inner shareable. XN means
execute-never at both EL0 and EL1 (UXN and PXN set). Every writable entry is
execute-never, so no entry is both writable and executable. Images other than
the OS keep read-only data in the text block and their data from `0x4120_0000`
(`platform/a733-smp-cached/link.ld`); the OS link script
(`apps/os/link.patch`) gives read-only data its own block, described in
the next section. The two invalid
ranges inside the first 1 GiB of DRAM cover 114 MiB, so EL1 maps 910 MiB below
`0x8000_0000` and 12,174 MiB in all. The upper DRAM starts at level-1
entry 2 and ends in entry 12. Each slot used by the application image has
one level-2 table, as described below.

The local layout's rows `0x4800_0000`–`0x7900_0000` and
`0x8000_0000`–`0x3_4000_0000` exist only when the decode check passes; the
extended layout's pools exist always and its 1 GiB blocks only when the check
passes. All new entries use `A733_EL1_DRAM_BLOCK` from
`include/a733_device_memory_layout.h`, the word the memory qualification image
also uses. The ledger manages the usable upper DRAM and reserves the
application image extent for the kernel before admitting allocations.

The local layout differs in two more places. Its write-back pool, at most
2 MiB (4 MiB with the large NPU graph), lies after BSS and below `0x41f0_0000`
inside the write-back data blocks. When the image links an uncached pool, the
level-2 entry for `0x41c0_0000`–`0x41e0_0000` is Normal non-cacheable and
keeps the access-permission and execute-never bits of the data block it
replaces, so EL0 can read and write both local pools.

## Read-only data has its own execute-never block in the OS image

The OS link script (`apps/os/link.patch`) gives the text as many 2 MiB
blocks from `0x4100_0000` as the linked code needs, then places `.rodata`, the
exception tables and the other read-only sections, and last the boot record,
in one 2 MiB block at the next block boundary (`__os_rodata_block`), and starts
RAM at the block after it (`__os_ram_block`). An OS image with every device
service linked has about 2.1 MB of text, so its text takes two blocks, read-only
data lies at `0x4140_0000` and RAM starts at `0x4160_0000`. The table builder
(`platform/a733-smp-cached/memory.c`) copies the first text block's entry,
read-only and executable at EL1 and EL0 (EL3 executes it too), to each further
text block, and sets the read-only data block's level-2 entry to AP[2:1] = 0b11
with UXN and PXN: read-only at EL1 and EL0 and executable at neither. It refuses
a layout whose read-only data block does not end below `0x41f0_0000`, where
the storage-maintenance image keeps its session page; the OS image places
nothing there (`apps/os/link.patch`). Text, read-only data and
data therefore each remain level-2 block entries: the first 128 MiB of DRAM is
still 63 valid blocks and no level-3 table, so the TLB reach does not change.
EL3 keeps its read-write entry for the block, because it writes the boot
record (`os_boot`, `apps/os/admission.c`) with translation off.

The build identity is read-only data, so in the OS image it lies in this
block. The EL3 launcher (`platform/a733-smp-supervised/launch.c`), the
runner's launch request (`apps/board/prepare.py`) and the image check
(`tools/check-a733-smp.py`) admit it from `0x4100_0000` to the end of the
read-only data block, and only in a load segment that is not writable. The image
check requires that block to start at most at `0x41a0_0000`, so the launcher and
the runner bound the identity by `0x41bf_ffe0`.

With the uncached block linked, the device pool must end at or
below `0x41c0_0000` (`ASSERT(... __device_pool_end <= 0x41c00000 ...)` in
`platform/a733-smp-cached/link.ld`); without it, at or below `0x41f0_0000`
(`platform/a733-smp-cached/link.ld`).
The linker enforces those boundaries for the core. The application image
grows within its own loader address range.

[checks/kernel-xn.py](../checks/kernel-xn.py) runs each OS image's own table
builder under Unicorn and walks the EL1 tables with their hierarchical bits.
It fails on any page that EL1 or EL0 can write and either level can execute,
on a physical page that is writable through one address and executable through
another, on any page of a read-only section or of the boot record that is
writable or executable, on executable data, on code that EL1 cannot execute,
and on any level-3 table or block count other than 63 in the first 128 MiB.
Six mutations of the walked tables each trip one rule: text made writable,
text made execute-never, read-only data made executable at EL1 and at EL0, the
boot record placed in the text block, and the read-only data block split
into 4 KiB pages with unchanged permissions. The gate runs it on every OS
image and checks the application blocks where the image declares them.

## Application image blocks

The application image starts at `0x8000_0000` and ends at its linked BSS
end rounded to a 2 MiB boundary. The ELF program headers give the loaders
the file-backed bytes and the full memory spans. FEL and the card's stage-2
loader address these bytes below 4 GiB.

| Linked span | Access |
| --- | --- |
| Text | read-only and executable |
| Read-only data | read-only and execute-never |
| Data and BSS | read-write and execute-never |

The boot table builder splits the 1 GiB entries that contain the image
into 2 MiB blocks. The loader's address range admits two such slots, so
the build reserves two 4 KiB level-2 tables. The ledger adopts the tables
and reserves the image span as one kernel extent. The application's tasks,
constructors and init hook run its text at EL1, as the OS runs its own.

## The DRAM decode check gates every entry above the boot image

A write-back block receives speculative reads as soon as it is mapped. A read
of an address that the DRAM controller aliases or that the boot0 firewall
protects could return another region's data or raise an SError. The builder
therefore runs `a733_dram_decode_check(ranges, count)` on core 0 at EL3, after
`a733_cpu_coherence_tables()` and before the table checksum, with the ranges
it is about to map: `0x4800_0000`–`0x7900_0000` (local layout only) and
`0x8000_0000`–`0x3_4000_0000`. The OS links the address test in
`drivers/dram/a733_dram_decode_probe.c`. It writes a token in an EL3
scratch word and a second token in the reserved top block, then checks
for aliasing at address-bit partners and range endpoints. The ranges
exclude both write locations. The board's Non-secure memory tests cover
access through the resulting map.

When the check returns 0, the builder leaves those upper entries invalid.
An image with an application span requires those entries and returns a
preparation failure if they are unavailable. Cached diagnostic images
that link the weak check retain their lower map. The application image
tables enter the checksum that every core verifies before using the shared map.

## The GPU output region is read-only at EL0 and EL1 in the GPU linear OS image

The OS image built with GPU linear layers (`SUNSTONE_A733_OS_GPU_LINEAR`)
compiles the builder with `A733_GPU_OUTPUT_EL0_READ_ONLY`. The builder then
rewrites local-layout level-2 entries 54 and 55,
`0x46C0_0000`–`0x4700_0000`, with AP[2:1] = 0b11, the value of the text
block, and keeps UXN, PXN, write-back and inner shareable. AArch64 stage-1
permissions cannot give EL1 write access together with EL0 read-only access,
so EL1 loses write access too. No CPU store can therefore leave a dirty line
over the GPU's output. The GPU kernel's completion must use `DC CIVAC`, which
needs read permission only, because `DC IVAC` is checked as a write and faults
on the region. EL3 keeps its read-write entries. The builder stops with
`#error` when the definition meets the extended layout.

`aarch64_device_translate_el0()` in `arch/aarch64/device_memory.c` translates
an address with the EL0 permission check (`AT S1E0R`, `AT S1E0W`). It runs at
EL1 with the MMU on and has the signature, sequence and cost of
`aarch64_device_translate()`: one `ISB` and no `DSB`.

## One translation per 2 MiB block proves the pool mapping

A level-2 block descriptor gives one output address, one memory attribute
and one permission to all 2 MiB it maps. One address translation (`AT`) of
any address in the block therefore reports what every page of the block
reports. Extended pool preparation makes one write translation per 2 MiB
block: 384 for `dma32` and 8 for `uncached`. Local pool preparation in images
whose tables come from the cached builder or from `platform/a733/platform.c`
makes one write translation at the pool start and one at each following
2 MiB boundary below the end: two or three for 2 MiB pools, and three with
the large NPU graph.

This holds only while every pool entry is a block descriptor. The QEMU
fixtures in `checks/device-memory-capacity.py` compare all 1,024 EL1 level-1
and level-2 entries of the builder with the table above. They run the
extended layout and three local-layout images: with the uncached pool,
without it, and with the read-only GPU output view. Each runs with the decode
check passing and failing. They also check that every valid level-2 entry is a block
descriptor and that no valid entry is writable and executable. A change to
any entry, including one that splits a pool block into pages, fails that
comparison.

The stride is a link-time constant, `a733_local_pool_stride`. `memory.c`
defines it as 2 MiB. `platform/a733/platform.c`, which maps image RAM with
2 MiB level-2 block descriptors only, defines the same value except in cached
single-core images, which link `memory.c`. A weak default of 4096 beside the
check in `include/a733_memory_critical.h` makes every other image check
each page. The golden comparison covers the tables of `memory.c`; those of
`platform.c` have none, and hold only level-2 block descriptors for image
RAM.

The capacity check also finds every branch to a pool preparation in each
built image. An image that links local pools must call each linked
preparation. An extended-layout image may call them only from
`a733_device_memory_prepare()`, because a call from elsewhere, such as
`platform_init()`, makes that function refuse and stops the boot.

Level-1 entry 0, the MMIO block, has a shareability field of zero in the
builder's tables. Two monitor variants (`apps/storage-read-single-core/monitor.c`
and `apps/dsi-scanout/monitor.patch`) set its outer-shareable field after the
tables are prepared. That write changes no pool entry, and the capacity check
scans the sources and fails on any later write to the cached tables of
another form. Once the table builder sets the field itself and those writes
are deleted, the golden entry changes with it.

## What the map does not protect

- Nothing separates the application from the OS in the OS image (the first
  section): an application bug can corrupt any OS state.
- In the cached diagnostic images, kernel data, kernel stacks and FreeRTOS
  lock words are writable at EL0.
- Read-only data of images other than the OS shares the executable text
  block.
- Admitted NPU models stay writable. A read-only model mapping would change
  the tables after preparation, which needs a mapping generation counter.
- `SCTLR_EL1.WXN` is not set. The golden comparison already refuses any
  writable executable entry.
