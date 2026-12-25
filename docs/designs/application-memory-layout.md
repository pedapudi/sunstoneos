# Application memory layout

An application links statically into the OS Executable and Linkable Format
(ELF) binary and runs at Exception Level 1 (EL1, the kernel privilege level)
in the kernel's single page table. Application tasks call the SDK directly
and share the kernel's trust domain. The loader places the linked OS and
application segments, while a unified physical allocator called the memory
ledger tracks ownership of all remaining usable DRAM and supplies working
buffers, stacks, C heap growth, and device buffers. Image code, static data,
and ordinary working buffers use an identity map (virtual address equals
physical address), while guarded stacks and the FreeRTOS kernel heap use
virtual alias addresses.
[EL1 memory map](../memory-protection.md) ·
[Ledger setup](../../apps/os/large.c)

## The memory map

The Orange Pi Zero 3W's 12 GiB of DRAM spans physical addresses
`0x4000_0000` to `0x3_4000_0000` (exclusive). Boot page tables and address
decode checks determine which spans the ledger may allocate.

| Physical span | Use |
| --- | --- |
| `0x4000_0000` to `0x4100_0000` | `boot0` and launcher |
| `0x4100_0000` to `0x4200_0000` | OS core image, linked C heap (`1 MiB` base), and fixed pools where present |
| `0x4200_0000` to `0x4220_0000` | Secure monitor and boot tables |
| `0x4220_0000` to `0x4800_0000` | Boot assets and fixed reservations |
| `0x4800_0000` to `0x7900_0000` | Ledger-managed part of the first DRAM slot, subject to decode admission |
| `0x8000_0000` to `0x3_4000_0000` | Application image area (below 4 GiB) and upper ledger memory, subject to decode admission |

The ledger reserves the linked application segments, its own allocator
metadata, and any bench FAT32 volume inside admitted DRAM. On a bench boot,
the board runner places the FAT32 volume outside ELF `PT_LOAD` segments and
below 4 GiB. On a card boot, the FAT32 volume resides on the microSD card.
The boot DRAM decode probe reserves the top 2 MiB of DRAM. Passing the
decode probe confirms CPU address decoding across the full 12 GiB range,
while each peripheral driver validates its own direct memory access (DMA)
address reach and cache coherence independently.
[Image layout record](../../tools/memory_layout.py) ·
[Bench volume placement](../../tools/board_images.py)

### Hardware bounds

Every device buffer must fall inside the physical address window reachable by
every hardware master that accesses it. The ledger enforces those address
widths and alignment bounds when a driver declares its device constraints.
A valid CPU pointer never proves that a peripheral can reach that address.
The graphics processing unit (GPU) and neural processing unit (NPU) program
their own translation tables, while camera, display, 2D graphics
accelerator (G2D), deinterlacer, and video codec paths use the system
input-output memory management unit (IOMMU) where supported. Keep physical
addresses and buffer lifetimes under the owning driver.
[DMA address widths](../dma-address-width.md) ·
[Device owners](unified-memory.md#device-owners)

## Application image area

The OS core starts at `0x4100_0000`, while application objects live in a
separate image area starting at `0x8000_0000`. The linker aligns
application code (`.text`), read-only data (`.rodata`), and writable data
plus zero-initialized storage (`.data` and `.bss`) onto 2 MiB block
boundaries and rounds the end of `.bss` up to a 2 MiB boundary. EL1 maps
code read-only and executable, read-only data read-only and execute-never,
and writable data and `.bss` read-write and execute-never. The ledger
preserves those descriptors when adopting the kernel page tables. Because a
branch from `0x8000_0000` to OS code at `0x4100_0000` exceeds the 128 MiB
range of an AArch64 `BL` instruction, the linker inserts range-extension
thunks automatically.
[Linker layout](../../apps/os/link.patch) ·
[Application permissions](../memory-protection.md#application-image-blocks)

### Application link limit

The application image area ends at or below 4 GiB (`0x1_0000_0000`) because
both Allwinner's FEL USB loader and the stage-2 microSD loader use 32-bit
load addresses. The board runner inspects ELF `PT_LOAD` program headers,
uploads initialized bytes to their linked addresses, and reserves the full
segment memory size (`p_memsz`) when placing the bench volume. The card-slot
tool packages application segments as sparse extents for stage 2, and early
startup zeroes `.bss`. Keep large inputs such as neural-network weights as
files on the FAT32 volume and load them at run time with `ss_file_read()`
into application-owned memory.
[Card slots](../boot-slots.md#sparse-slots) ·
[Application guide](../application-guide.md#inputs-and-outputs-are-files-on-the-volume)

## Heap, stacks and constructors

Newlib starts with the 1 MiB linked C heap and requests additional pages
from the ledger inside `_sbrk` / `_sbrk_r`. It first tries to extend
contiguously at the current break, then searches for a free extent at a
higher address. Each growth request rounds up to 4 KiB pages and asks for
at least one quarter of the current extent so growth calls scale
logarithmically with heap size. Newlib supports noncontiguous extensions
above the current break. Global constructors and `<name>_init` run at EL1
after ledger initialization and before the scheduler starts. While tasks
run, newlib's recursive mutex serializes heap growth. The ledger marks
every extension as permanent heap memory, so neither `ss_memory_release()`
nor a device close returns those pages even after the break moves to a new
extent. Release individual `malloc` blocks with `free()`.
[Newlib heap](../../runtime/newlib.c) ·
[Application startup](../../apps/os/application.c)

### Shared OS heap

FreeRTOS kernel allocations (`pvPortMalloc`) use a separate shared heap
backed by zeroed ledger spans mapped at virtual alias addresses derived
from their physical offsets. Adjacent free blocks inside a span coalesce.
When the final block in a span is freed, the allocator tears down its
virtual aliases and invalidates their Translation Lookaside Buffer (TLB)
entries before returning the backing pages and any empty page tables to the
ledger.
[FreeRTOS heap](../../apps/os/shared-heap.c) ·
[Alias mapping and teardown](../../apps/os/large.c)

### OS stack bounds and guards

The OS maps the main task stack (64 KiB by default) and GPU peer stacks at
admission. Service, idle, and dynamically allocated FreeRTOS task stacks
come from the guarded system stack allocator, which rounds each stack to
4 KiB pages and maps it immediately above an unmapped 4 KiB guard page.
Caller-supplied static stacks depend on the caller's own storage. Native
EL1 continuation and exception stacks use separate guarded mappings backed
by protected monitor memory. Compiler stack-clash probes
(`-fstack-clash-protection -mstack-probe-size=4096`) touch every 4 KiB page
of a large frame so stack overflow hits the guard page instead of jumping
past it. Recorded stack watermarks apply only to the workloads exercised so
far and do not establish a general upper bound across all configurations.
[Stack allocators](../../apps/os/large.c) ·
[EL1 stack mappings](../../platform/a733-smp-cached/memory.c) ·
[Board stack records](../evidence/application-memory-layout.jsonl)

## Memory requests while the application runs

`ss_memory_acquire()` allocates a contiguous extent rounded up to 4 KiB
pages (or 2 MiB blocks whenever `SS_MEMORY_GPU_READ` or
`SS_MEMORY_GPU_WRITE` is set). An allocation can fail with
`SS_MEMORY_NO_SPACE` even when total free RAM is sufficient if no single
contiguous extent satisfies the requested size, alignment, and device
address bounds. Acquisition zeroes the extent on the calling task outside
the ledger lock. With `SS_MEMORY_CPU_ONLY`, zeros can remain in coherent
CPU caches. Other write-back allocations clean their caches during
preparation. Use device-specific buffers or explicitly admitted memory for
DMA transfers.
[Memory API](../../apps/os/memory.c) ·
[Allocator](../../kernel/umem/umem.c)

Ordinary extents keep the kernel's read-write identity mapping, even if the
caller passes only `SS_MEMORY_READ`. Write-back GPU output extents switch
their CPU block descriptors to read-only so dirty CPU cache lines cannot
later overwrite GPU writes. Non-cacheable GPU memory (`SS_MEMORY_UNCACHED`)
allows both CPU and GPU writes when requested. Cache-policy and permission
changes edit the kernel's single EL1 table and broadcast TLB invalidations
without switching address spaces.
[Cache policy and permissions](../../kernel/umem/umem_policy.c)

`ss_memory_release()` accepts the exact base pointer returned by
`ss_memory_acquire()` and checks ownership in the ledger. Device services
release their own allocations at close or retirement. The ledger holds GPU
leases through context teardown and tracks allocation generations for G2D,
display, deinterlacing, and video encoding, returning `SS_MEMORY_BUSY`
while any device still holds the extent. Normal release transfers ownership
back to the ledger while leaving the kernel identity mapping intact, so
callers must retire all CPU and device accesses before calling release to
avoid accessing memory later reused by another allocation.
[Release and GPU leases](../../apps/os/large.c)

### Allocation and translation costs in control loops

Allocate and touch control-loop buffers and spawn workers during startup.
Keep `malloc` heap growth, large `ss_memory_acquire()` calls, device opens
that alter cache policies, and buffer release outside periodic real-time
loops. Those paths can acquire shared allocator locks, zero or cache-clean
memory proportional to buffer size, or issue cross-core TLB invalidations.
Bulk inference on other cores can still perturb a control loop through DRAM
bandwidth and shared translation maintenance, so measure worst-case latency
under realistic inference, capture, and storage traffic before fixing a
deployment budget.
[Performance architecture](../performance-architecture.md)

## Recovery

A stack-guard fault or other synchronous exception in an application task
fails the board, saving the first-failure record in retained real-time
clock (RTC) breadcrumbs before the watchdog resets the system. On a normal
bench finish, the runner halts the application and device owners, reads
results over USB0, and sends `reboot usb`, resetting into FEL without
preserving DRAM.
[Bench ending and fault handling](failure-return.md)

## Qualification and open work

- **Host and emulator.** Host checks verify linked addresses, EL1 page
  permissions, and exception-stack mappings. QEMU tests exercise stack
  guard faults, C heap growth, constructor allocation, runtime acquire and
  release, and admitted lower and upper DRAM spans.
  [Layout check](../../checks/memory-layout.py) ·
  [Permission check](../../checks/kernel-xn.py) ·
  [Table walks](../../checks/cpu-table-walks.py) ·
  [QEMU boot checks](../../checks/qemu-os-boot.py)
- **Board.** Port 3-3 demonstrated 256 MiB and 1 GiB allocations and
  releases on both Cortex-A55 and Cortex-A76 cores, plus a GPU job backed
  by runtime allocations. Port 3-1 demonstrated ledger-backed stacks and
  heap under GPU, Secure Shell (SSH), and MicroPython workloads, as well as
  card boot of an image with relocated application sections.
  [Region qualification](../status/large-regions.md#qualification) ·
  [Stack and heap records](../evidence/application-memory-layout.jsonl) ·
  [Card boot records](../evidence/card-fel-recovery.jsonl)

Remaining qualification covers buffer release during queued jobs, release
after a failed stop, and confirmed retirement under concurrent device
traffic and a periodic control loop. Video encoder callers must keep both
input and output buffers alive from submission through close, and HDMI
callers must keep submitted frames immutable until `ss_display_off()`
succeeds.
[Media allocation holds](../../apps/os/large.c) ·
[Runtime heap growth](../../apps/os/memory.c)
