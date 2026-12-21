# Application memory layout

The application links into the OS ELF and runs at EL1 in the kernel's
translation table. Application tasks call the SDK directly and share the
kernel's trust domain. The loader places the linked image. A common allocator,
the memory ledger, records ownership of the remaining usable DRAM and supplies
working memory, stacks, heap growth and device buffers. The identity map gives
image and working memory the same virtual and physical address. Guarded stacks
and the FreeRTOS heap use virtual aliases. [EL1 memory map](../memory-protection.md) ·
[Ledger setup](../../apps/os/large.c)

## The memory map

The board's 12 GiB of DRAM runs from `0x4000_0000` to `0x3_4000_0000`,
exclusive. The boot tables determine which spans the ledger may allocate.

| Physical span | Use |
| --- | --- |
| `0x4000_0000` to `0x4100_0000` | Boot0 and launcher |
| `0x4100_0000` to `0x4200_0000` | OS core image, linked C heap and fixed pools where present |
| `0x4200_0000` to `0x4220_0000` | Secure monitor and boot tables |
| `0x4220_0000` to `0x4800_0000` | Boot assets and fixed reservations |
| `0x4800_0000` to `0x7900_0000` | Ledger-managed part of the first DRAM slot, subject to decode admission |
| `0x8000_0000` to `0x3_4000_0000` | Application image and ledger memory, subject to decode admission |

The ledger reserves the linked application span, allocator metadata and any
bench volume in admitted DRAM. The board runner places the bench FAT32 image
outside the ELF load segments and below 4 GiB. With card boot, the FAT32
volume resides on the card. The boot decode probe retains the top 2 MiB of
DRAM. The decode check establishes address decode. The individual devices
establish DMA reach and coherence through their own admission and tests.
[Image layout record](../../tools/memory_layout.py) ·
[Bench volume placement](../../tools/board_images.py)

### Hardware bounds

Device allocations must fit the physical aperture of every master that uses
them. The ledger applies those limits and alignment requirements when the
owner declares the devices. A CPU address or a successful CPU access does
not establish device access. The GPU and NPU program their own translation
tables, and camera, display and codec paths use the system IOMMU where
supported. Keep addresses and lifetimes with the owning driver.
[DMA address widths](../dma-address-width.md) ·
[Device owners](unified-memory.md#device-owners)

## Application image area

The OS core starts at `0x4100_0000`. Application objects form a separate image
area at `0x8000_0000`. The linker starts text, read-only data and writable
data on 2 MiB boundaries and rounds up the end after BSS. EL1 maps text
read-only and executable, read-only data read-only and execute-never, and
writable data and BSS read-write and execute-never. The ledger keeps those
descriptors when it adopts the kernel's tables. A call from the application
area to the OS can exceed the 128 MiB reach of `BL`, so the linker emits a
range-extension thunk when needed.
[Linker layout](../../apps/os/link.patch) ·
[Application permissions](../memory-protection.md#application-image-blocks)

### Application link limit

The area ends at or below 4 GiB to fit the FEL and card-loader address limits.
The board runner reads the ELF's `PT_LOAD` program headers. It places the
initialized bytes at their linked addresses and accounts for the full segment
size when placing other data. The card-slot tool packages the application
segments as extents for stage 2. Startup zeroes BSS. Large inputs such as model
weights can stay in files on the volume and be loaded with `ss_file_read` into
application-owned memory.
[Card slots](../boot-slots.md#sparse-slots) ·
[Application guide](../application-guide.md#inputs-and-outputs-are-files-on-the-volume)

## Heap, stacks and constructors

Newlib starts with the linked heap and obtains more pages from the ledger in
`_sbrk`. It first requests an extension at the current end, then looks for a
free extent above it. Growth rounds to 4 KiB pages and requests at least one
quarter of the current extent to limit growth calls. Newlib handles a
noncontiguous result above its current heap. Constructors and the
application's init hook run at EL1 after ledger setup and before the
scheduler. Newlib's allocator lock serializes heap growth while tasks run.
The ledger marks each extension as heap memory. Neither an application
release nor a device close can return those pages, even after the break
moves to another extent. Use `free` for blocks obtained from `malloc`.
[Newlib heap](../../runtime/newlib.c) ·
[Application startup](../../apps/os/application.c)

### Shared OS heap

FreeRTOS allocation through `pvPortMalloc` uses a separate heap. It takes
zeroed spans backed by ledger pages and maps them at virtual addresses
derived from their physical offsets. Adjacent free blocks within a span
coalesce. Freeing the last block in a span removes its aliases and
invalidates their translations before the backing pages and any empty page
tables return to the ledger. [FreeRTOS heap](../../apps/os/shared-heap.c) ·
[Alias mapping and teardown](../../apps/os/large.c)

### OS stack bounds and guards

The OS maps the main and GPU peer stacks at admission. The main stack
defaults to 64 KiB. Service, idle and dynamically allocated FreeRTOS task
stacks use the guarded system stack allocator. Stack backing is rounded to
4 KiB pages and mapped above an unmapped 4 KiB guard. A caller-supplied
static stack depends on the caller's storage. The native EL1 continuation
and exception stacks have a separate guarded mapping backed by protected
monitor memory. Compiler stack probes touch intermediate pages of a large
frame so that a growing stack faults on the guard. Watermarks describe the
depth reached by an exercised workload. A general stack-depth bound still
requires coverage of the other paths and configurations.
[Stack allocators](../../apps/os/large.c) ·
[EL1 stack mappings](../../platform/a733-smp-cached/memory.c) ·
[Board stack records](../evidence/application-memory-layout.jsonl)

## Memory requests while the application runs

`ss_memory_acquire` obtains a contiguous extent rounded to 4 KiB pages,
or to 2 MiB blocks when a GPU access flag is set. A request can fail even
when enough bytes are free in total if no extent meets the size, alignment
and device constraints. Acquisition zeros the extent on the calling task,
in steps outside the ledger lock. With `SS_MEMORY_CPU_ONLY`, coherent CPU
caches can retain the zeros. Other write-back allocations clean the extent
during preparation. Use device-specific buffers or explicitly admitted
device-access memory for DMA.
[Memory API](../../apps/os/memory.c) ·
[Allocator](../../kernel/umem/umem.c)

Ordinary extents use the existing read-write identity map, including with
only `SS_MEMORY_READ` requested. Write-back GPU output uses read-only CPU
block descriptors to prevent dirty CPU lines from later overwriting the
GPU's output. With non-cacheable GPU memory, both CPU and GPU writes are
permitted when requested. Cache policy changes and GPU output permission
changes update the kernel's block descriptors and invalidate affected
translations. There is one EL1 table and no address-space switch in this
path. [Cache policy and permissions](../../kernel/umem/umem_policy.c)

Release takes the base address and checks ledger ownership. Device classes
release their own allocations after close or retirement. The ledger holds
GPU leases through context teardown and records the allocation generation
used by G2D, display, deinterlacing and encoding. Release returns
`SS_MEMORY_BUSY` while a device holds the extent. Normal release changes
allocation ownership, and the identity mapping remains accessible. The
caller must retire all CPU and device access before releasing an extent.
An old pointer can access memory that has since been reused.
[Release and GPU leases](../../apps/os/large.c)

### Allocation and translation costs in control loops

Allocate and touch control-loop buffers and create workers during setup.
Keep `malloc` growth, large runtime acquisitions, device opens that change
cache policy, and buffer release out of the periodic loop. Those operations
can take shared allocator locks, zero or clean memory proportional to the
request, or broadcast translation invalidations. Bulk inference on another
core can still affect the loop through DRAM traffic and shared translation
maintenance. Measure worst-case control-loop latency with representative
inference, capture and storage activity before choosing a deployment budget.
[Performance architecture](../performance-architecture.md)

## Recovery

A guard fault or other synchronous exception in an application task is a
board failure. The failure record survives in RTC breadcrumbs and the
watchdog resets the board. In a normal bench finish, the runner halts the
application and device owners, reads results over USB0, then sends
`reboot usb`. The board resets into FEL. Bench runs reject DRAM preservation.
[Bench ending and fault handling](failure-return.md)

## Qualification and open work

- **Host and emulator.** Host checks verify linked placement, EL1
  permissions and native exception-stack mappings. QEMU exercises task
  stack guard faults, heap growth, constructor allocation, runtime acquire
  and release, and admitted lower and upper memory.
  [Layout check](../../checks/memory-layout.py) ·
  [Permission check](../../checks/kernel-xn.py) ·
  [Table walks](../../checks/cpu-table-walks.py) ·
  [QEMU boot checks](../../checks/qemu-os-boot.py)
- **Board.** Port 3-3 demonstrated 256 MiB and 1 GiB allocations and release
  on A55 and A76, and a GPU job using runtime allocations. Port 3-1
  demonstrated ledger-backed stacks and heap under GPU, SSH and MicroPython
  workloads, and card boot of an image with relocated application sections.
  [Region qualification](../status/large-regions.md#qualification) ·
  [Stack and heap records](../evidence/application-memory-layout.jsonl) ·
  [Card boot records](../evidence/card-fel-recovery.jsonl)

Qualify release during a queued job, after a failed stop and after confirmed
retirement under concurrent device traffic and a periodic control load.
The encoder client keeps both allocations alive from submission until close.
HDMI callers keep submitted pixels unchanged until successful shutdown.
[Media allocation holds](../../apps/os/large.c) ·
[Runtime heap growth](../../apps/os/memory.c)
