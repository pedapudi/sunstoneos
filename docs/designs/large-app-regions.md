# Design: large application regions in upper memory

**Status** — The OS implements runtime allocation through the unified ledger.
The current application uses the kernel's EL1 identity map. The EL0
declared-region design applies to the table-builder checks and the named probe
and earlier OS images in [Qualified figures](#qualified-figures). Runtime
qualification and open work are in the [status page](../status/large-regions.md).

The installed map spans 12 GiB. The current ledger takes decoded ranges
starting at `0x48000000` and ending below `0x340000000`, less reservations
including the top 2 MiB. The 11 GiB figure describes the address interval at
and above `0x80000000` used by the EL0 design below.

## Decisions

The decisions in this table describe the EL0 declared-region design.

| Question | Decision |
| --- | --- |
| Who owns upper memory | The EL0 helper in `kernel/appmem/app_region.c` owns region records for the table builder and probe. The current OS uses the unified ledger in `kernel/umem/umem.c`. |
| Isolation between applications | Each application has its own address space: a copy of the kernel's level-1 table plus the application's regions, selected by TTBR0 with the application's ASID. |
| Isolation from DMA masters | A region is reachable by a master only through an explicit device grant (interface below). No master is granted any region at load or at start. |
| Mapping | 1 GiB blocks for every 1 GiB slot that a region covers whole; 2 MiB blocks for the rest. Regions of 1 GiB or more are placed on a 1 GiB boundary. |
| Memory type | Normal write-back, write-allocate, inner shareable (MAIR index 1), never executable. |
| Access | Read-only or read-write at EL0, as declared. Only the OS writes the region during load, through the kernel's table. |
| Source | A file on the FAT or exFAT volume, or a raw extent of the card, read through the existing card driver and file system port. A SHA-256 digest of the content is required. |


## What exists

These are the inputs and mappings for the EL0 region experiments.

- The boot tables map `0x8000_0000`–`0x3_4000_0000` with eleven 1 GiB blocks at EL1 only, when `a733_dram_decode_check()` passes ([memory-map-12g.md](memory-map-12g.md)). The OS image links the address-test definition (`drivers/dram/a733_dram_decode_probe.c`); the default definition returns 0 and maps nothing, so an image with it has no usable ledger ranges.
- The boot tables are one set, built at EL3 with the MMU off and installed in TTBR0 on every core. Every EL0 task shares them, so an EL0 task can reach any address that has an EL0 mapping; the 48 MiB application window `0x4400_0000`–`0x4700_0000` is shared by all EL0 code ([memory-protection.md](../memory-protection.md)). Per-application root tables add the regions.
- TCR_EL1 has a 39-bit input range, a 4 KiB granule and `A1` clear, so the ASID comes from TTBR0. MAIR index 1 is write-back, index 2 non-cacheable (`include/a733_cpu_coherence.h`).
- The SD driver reads with the controller's internal DMA engine in requests of up to 128 KiB below 4 GiB ([the SD card reference](../sd-card.md)). The OS reads a file from the card's FAT32 volume with its own FAT32 reader (`drivers/storage/fat32_rw.c`).
- The board runner uploads at about 0.55 MB/s, so 730 MB takes about 22 minutes by upload.

## Ownership and isolation

The ledger is the only allocator of upper memory. `app_region_ledger_init()`
receives the ranges that the decode check passed. With no ranges every request
fails with `APP_REGION_NO_SPACE`, so an image whose decode check fails cannot
hand out unmapped memory. `app_region_acquire()` rounds the size up to 2 MiB,
places it, and records the owner. It refuses a zero or overflowing size, a
write-only access, a full ledger (its storage holds every declared region) and
a request that no free gap holds. A refusal changes nothing.

Isolation rests on the tables, not on a software check:

1. `app_space_build()` copies the kernel's level-1 table into the
   application's root. Slots 0 and 1 (MMIO and the first gigabyte of DRAM)
   stay byte-identical, so every application keeps the kernel's mappings.
2. In slots 2 to 12 (upper memory) the copy keeps the kernel's EL1-only block
   except where the application owns bytes. There the block, or a level-2
   table, gives EL0 read access (AP[2:1] = 0b11) or read-write access
   (0b01).
3. A task of application A runs with A's TTBR0. It faults on every byte of
   another application's region, on every byte of upper memory it does not
   own, and on the byte after its own region (permission fault), because the
   kernel's EL1-only entry is the only mapping there.
4. EL1 code (drivers and the loader) keeps read access to all upper memory
   under every space, and write access under every space except one whose
   region is read-only: stage-1 permissions have no encoding for EL1 write
   with EL0 read-only. The loader therefore writes a region before the
   application's first task runs, while the kernel's table (ASID 0) is
   installed on the loading core.

**Non-global entries.** Every upper-memory entry carries `nG` and therefore an
ASID. The kernel's own entries use ASID 0. If the kernel's entries were
global, a TLB filled by a kernel access would hold a global entry that
matches the application's addresses under every ASID, and the application
would receive the kernel's EL1-only permission instead of its own mapping.
The reverse order creates two matching entries, a TLB conflict
(Arm ARM D8, "TLB conflict abort"). The host check shows both outcomes with a
TLB model, and `app_space_build()` refuses a kernel table whose
upper-memory entries are global or are not the expected blocks. The cached
table builder sets `nG` through `A733_EL1_DRAM_BLOCK`. With `nG` set no TLB maintenance is
needed at a context switch.

**Context switch.** The scheduler adapter already calls
`portTASK_SWITCH_HOOK(task)` after it selects the next task
(`kernel/scheduler/freertos.c`). The image defines the hook to read the
application space of the incoming task from its application task tag
(`configUSE_APPLICATION_TASK_TAG`) and, when it differs from the core's
current space, write TTBR0_EL1 and execute `ISB` before the exception return.
No scheduler file changes. The cost is one compare per switch and, for a
switch between spaces, one system-register write and one `ISB`; the board figure is under "Qualified figures".

**Release and later requests.** Releasing a region or granting one after the
application started rewrites a level-1 entry in the application's root. The
OS writes the entry invalid, executes `DSB ISH` and `TLBI ASIDE1IS`, `DSB ISH`,
writes the new entry, and executes `DSB ISH` and `ISB`, as the Arm ARM
requires for a break-before-make change of a block descriptor. The static
path, where every region is granted before the main task starts, needs none
of this.

## Page tables and TLB reach

A region is mapped with the largest blocks its position allows:

| Region | Leaf entries |
| --- | --- |
| 3 GiB at a 1 GiB boundary | three 1 GiB blocks, no extra table page |
| 1.5 GiB at a 1 GiB boundary | one 1 GiB block and 256 2 MiB blocks, one level-2 page |
| 102 MiB inside a slot | 51 2 MiB blocks, one level-2 page |

`app_region_acquire()` places a region of 1 GiB or more on a 1 GiB boundary
when a free one exists, because every whole slot then costs one level-1
entry. Otherwise it uses the smallest free gap, which keeps large gaps
whole. A space needs one root page plus one level-2 page per partly covered
slot: at most two pages per region, 12 KiB for a region of any size.

A weight-streaming pass over hundreds of megabytes touches one 2 MiB block
per 2 MiB read at worst, and one TLB entry per gigabyte in the aligned case.
The descriptors do not set the contiguous bit: the Arm ARM allows a TLB to
coalesce sixteen contiguous level-2 entries, but no pinned source states that
the Cortex-A76 does, so the design claims no benefit from it.

Table memory comes from one page arena of 4 KiB pages. A build that does not
fit leaves the arena and the space unchanged (`APP_REGION_NO_TABLES`). The
arena reserves 16 pages (64 KiB); a space needs at most `APP_SPACE_PAGES` (13).


## Cache attributes

Regions are Normal write-back write-allocate, inner shareable, execute-never
at both levels: the descriptor of `A733_EL1_DRAM_BLOCK` with the
application's access bits. Inner shareable matches
every other DRAM entry of the kernel's tables, so the cores of both clusters
see one coherent copy. The loader writes through the cacheable
mapping and cleans nothing, because no master other than the CPU reads the
region during load. A master that is granted the region later follows the
pool rule of [memory-architecture.md](memory-architecture.md): clean before
the device reads, invalidate before the CPU reads what the device wrote.

## Device access (interface only)

The NPU and other masters reach a region only through a grant. The interface
is a pair of calls that no driver uses yet:

- `app_region_device_grant(ledger, device_class, owner, base, bytes,
  direction)` returns a grant record (physical base, bytes, direction,
  generation) when the extent lies inside a region owned by `owner`, inside
  the master's address limit from
  [dma-address-width.md](../dma-address-width.md) (NPU: physical below 2^40
  through the NPU MMU), and not already granted to a device in the opposite
  direction. It returns a refusal otherwise.
- `app_region_device_revoke(ledger, grant)` ends the grant after the driver
  has drained the master.

The ledger keeps one grant table per region. Region release is refused while
a grant exists. `app_region_owner_of()` already answers which application
owns a byte, so a driver can refuse a buffer inside a region without a
grant. The device grant adds a cache duty and an address-width check; it
adds no mapping, because the masters that matter (NPU, GPU) translate through
their own MMUs.


## File format and access

The loader runs in an OS task at EL1 on the core that owns the card. Its
source is one of two kinds, chosen in the declaration:

- **File.** A path on the card's FAT32 volume, read with the OS FAT32
  reader (`drivers/storage/fat32_rw.c`). The file is read-only.
- **Raw extent.** A first sector and a byte length on the card, outside every
  partition and the boot area, read with the same driver. A raw extent
  needs no file system and no write to one.

Both kinds require a SHA-256 of the whole source in the declaration, and the
loader refuses an all-zero digest. The loader reads in requests of 128 KiB
into two bounce buffers below 4 GiB, so the controller fills one while the
CPU copies and hashes the other (a single copy per byte). It stores into the
region through the kernel's table. It reports progress as bytes loaded after
every request and sets the region ready only when the digest matches. A
digest mismatch, a short file, a read fault or an expired deadline marks the
region failed, leaves its contents unspecified and fails the application's
start the way an authentication failure of an input region does.

The controller's descriptor holds the buffer address shifted right by 2, which
would reach `2^34`, but no board result shows a transfer into memory above
4 GiB and [dma-address-width.md](../dma-address-width.md) lists no address
limit for SD, so direct transfer into the region is not used. The bounce copy runs at memory
bandwidth (above 5 GB/s on one A55 core, measured in
[dram-bandwidth.md](dram-bandwidth.md)) and costs under 3% of a read.


## The application's memory in the OS image

The OS derives ledger ranges from the boot tables and reserves the application
image and bench volume before admitting owners. `ss_memory_acquire` takes
whole 4 KiB pages, or 2 MiB blocks for GPU access, and zeroes them on the
calling task. The C library heap grows from the same ledger. Applications
load large inputs with `ss_file_read`. The OS keeps ordinary extents
read-write in its identity map and protects write-back GPU output against
CPU stores. Release rejects extents held by a device class or mapped by a
GPU context. [OS ledger](../../apps/os/large.c) ·
[OS memory API](../../apps/os/memory.c) · [Application guide](../application-guide.md)

## OS integration

The `large-region-test` image acquires 1 GiB, reads `/input/read-test`
into it and reports the fold and bandwidth of 40 MiB and 1 GiB passes. Its
notification round trips measure task switching within the same kernel
address space. The `memory-acquire` image measures allocation, zeroing and
release on each cluster. [File test](../../apps/large-region-test/main.c) ·
[Allocation test](../../apps/memory-acquire/main.c)

The camera class prepares a fixed frame ring at stream start and keeps a
slot held until the capture token is released. Retaining that slot through a
downstream fence also requires the consumer to hold the backing extent.
The current G2D interface validates an allocation base, while the camera
returns a frame's plane addresses within the ring. The current GPU queue
admission requires GPU access bits, and the camera's held allocations lack
those bits. A direct capture-to-accelerator path needs to bind the capture
token and actual span to downstream completion and drain both devices
before returning their pages. [CSI owner](../../apps/os/camera.c) ·
[G2D owner](../../apps/os/g2d.c) · [GPU ledger leases](../../apps/os/large.c)

## Host checks

`checks/app-region.py` compiles the ledger and the table builder with the sanitizers and walks the tables with a separate model of AArch64 stage-1 translation (4 KiB granule, 39-bit input, levels 1 and 2, access flag, AP and execute-never bits; the model aborts on a descriptor bit it does not model).

It covers:

- an application reaches every sampled byte of its region at EL0 and a second application and the kernel's EL0 view fault on the same bytes;
- bytes below and above each region fault in every space;
- a read-only region faults on an EL0 write while the kernel's table gives EL1 write access;
- block counts and page counts (three 1 GiB blocks for 3 GiB, one 1 GiB block plus 256 2 MiB blocks for 1.5 GiB, 51 2 MiB blocks for 102 MiB, with 1, 2 and 2 pages);
- kernel mappings identical in every space;
- refusals (too large, zero, write-only, overflow, full ledger) that leave the ledger unchanged, exact-fit success and release restoring memory;
- an empty usable list;
- an undersized table arena leaving the space unbuilt;
- a TLB model with global and ASID-tagged entries that shows no conflict and no stale permission with non-global upper entries and both failures with global kernel entries.

A mutation that gives read-only regions write permission fails the check.

## Qualified figures

The rows report the conditions of the EL0 experiments and their reference memory and storage runs. Current runtime evidence is listed in [the status page](../status/large-regions.md).

| Run | Figure | Record (file) |
| --- | --- | --- |
| Memory qualification image, window scan and page signature over `0x4400_0000`–`0x3_4000_0000` | no alias, no beacon; scan 0.555 s, signature 0.975 s | `1793600664425885881-a871e54d` (memory-dma) |
| Probe image at boot clocks (494 MHz), 1 GiB region, three address spaces | isolation faults as designed; L2 TLB refills 3 per pass with 1 GiB blocks and 513 with 2 MiB blocks; 3.79 bytes per cycle in every mapping | `1793603354809199340-a4ed0f70` (memory-dma) |
| SD read, 160 requests of 128 KiB, profile 2 | 21.9 MB/s per request, 19.7 MB/s sustained | `1793602100319385552-a0551753` (storage) |
| FAT32 volume inspection | 1,907,437 clusters of 32 KiB, 14,912 FAT sectors, FSInfo hint equals the counted free clusters | `1793602559946667231-3a060254` (storage) |
| OS image, 512 MiB file load | 24.386 s, 22.0 MB/s, digest matched (reading 23.253 s, copy 0.154 s, hashing 0.979 s) | `1793633314510847134-f446c660` (memory-dma) |
| OS image, task switch and read bandwidth | 4.40 us per round trip in one space, 4.36 us with a TTBR0 write at each switch; one A76 core reads 12.79 GB/s (40 MiB window) and 12.66 GB/s (1 GiB) | `1793632829779717086-f7d0d1cf` (memory-dma) |
| 6 GiB region, one A76 core | read 12.66, write 12.16, copy 5.84 GB/s over the whole region; 805,306,368 words verified with 0 mismatches | `1793637177478128324-7b885910` (memory-dma) |
| 6 GiB region isolation | level 2 translation fault below the region, level 1 permission fault above it and from a task outside any application space | `1793638861895715015-a7176fec`, `1793638933466934204-4dc4152d`, `1793638990638144080-9a9aad2d` (memory-dma) |

The loader's load time is bounded by the card: 23.25 s of the 24.386 s is reading, within 12 percent of the 25 MB/s raw ceiling of the 4-bit 50 MHz high-speed bus mode (`SUNXI_MMC_SD_HIGH_SPEED4`, `apps/os/large_sd.c`). The loader reads the 24 MHz counter for its times, issues the next request before it hashes the current piece (`sd_submit` steps the controller until the command is issued), it hashes with the SHA-256 instructions (`drivers/storage/storage_digest_ce.S`) when `ID_AA64ISAR0_EL1` reports SHA2, with the C path otherwise. Copying by DMA straight into the region would save at most 0.15 s and hashing in parallel at most about 1 s; a faster bus mode (SDR104) is the storage task that would help. A region declared without a `sha256` is not hashed.

## Open work

Qualify the current EL1 file-read path and the lifetime of application
buffers mapped by media owners. For latency-sensitive workloads, prepare
rings, mappings and scratch memory at open, then measure capture-to-completion
and control wake latency under concurrent load. EL0 isolation would require
qualification of the scheduler hook, table teardown and ASID reuse.

## Sources

- Descriptor fields, AP encodings, `nG` and ASID tagging, TLB conflict
  aborts, break-before-make and the PMU event numbers: Arm ARM (DDI 0487),
  which is not pinned in this tree.
- Block placement: the pinned Trusted Firmware-A translation library maps a
  region with a block descriptor when the region covers the whole block and
  its addresses are aligned, and with a next-level table otherwise
  (`lib/xlat_tables_v2/xlat_tables_core.c`, `xlat_tables_map_region_action`).
  The builder follows that rule and adds the 1 GiB placement preference.
- Per-address-space TTBR0 and non-global user mappings follow the convention
  of Linux arm64 (`arch/arm64/mm/context.c`), which is not pinned here.
- Memory attributes and ASID width: `include/a733_cpu_coherence.h`.


## Left out

The EL0 region design covers single-owner extents without demand paging,
cross-application sharing or preservation across a returning development
run. Its device-grant interface remains unimplemented.
