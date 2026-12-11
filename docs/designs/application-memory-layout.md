# Design: application memory sized from the build and the session

Board qualification covers the ledger heap and main stack, session inputs and outputs, preserving runs, the NPU pool, run-time memory requests and the application image area. Host and emulator checks cover the layout record, scratch regions and preservation estimates. Host checks also cover guarded stack mappings. Complete task stack bounds and board measurements remain open as listed below.

Readers are assumed to know AArch64 stage-1 translation (Arm ARM DDI 0487, D8), the FreeRTOS SMP port, [memory-architecture.md](memory-architecture.md) and [large-app-regions.md](large-app-regions.md).

The build sizes the application image and the session sizes the allocations it declares. Placement depends on installed memory and the address widths of the devices that can access it. [Memory layout evidence](../evidence/application-memory-layout.jsonl)

## Limits

| # | Limit | Where it is set | State |
| --- | --- | --- | --- |
| 1 | Code and read-only data: 2 MiB | `CODE ... LENGTH = 2M` in `platform/a733-smp-cached/link.ld` and `apps/board-single-core/link.ld`; `IMAGE_RAM` in `apps/os/cpu-return-host.py` | Designed, not built: the application's code moves to its own image area, sized from the link ("Application image area" below). Today the OS and the application share the 2 MiB; an OS image has 0.75 MB of code and read-only data. |
| 2 | Data, bss, static stacks and heap: about 10 MiB | `RAM ... LENGTH = 14M` and `ASSERT(__bss_end <= 0x42000000)` in `link.ld`; `__heap_end <= 0x41c00000` in `cpu-return-host.py` | The heap grows from the ledger beyond its linked 1 MiB. OS service stacks use ledger backing. The early boot and EL1 exception stack backing stays in the image. |
| 3 | Input, work and output regions, GPU buffers, NPU pool: one 48 MiB window | `window` in `tools/memory_layout.py` | Lifted. Regions continue into the slot 1 area (`0x4800_0000..0x7900_0000`) and the upper memory (`0x8000_0000` to the installed memory). |
| 4 | EL0 reaches only `0x4000_0000..0x4800_0000` through the shared table | `platform/a733/platform.c` maps 64 blocks for EL0 | Lifted for regions the application is granted: its own tables map them (see "What EL0 reaches"). |
| 5 | Large regions exist only at build time | [status/large-regions.md](../status/large-regions.md) | Lifted by run-time requests (`ss_memory_acquire`). |

Other constants: the board runner uploads and backs up the FEL reach, `0x4000_0000..0x1_0000_0000` (`tools/board_images.py`); the boot-slot planner loads below `0x4700_0000` (`tools/boot-slots.py`). The ledger's entry storage is sized from the session's inputs, outputs and large regions (no fixed count). A space needs at most `APP_SPACE_PAGES` (13) table pages.

## Decisions

| Question | Decision |
| --- | --- |
| What sets an address | One record, `tools/memory_layout.py`, holds the addresses and bounds of the images. The session tool, the CPU-return host, `tools/board_images.py` and `tools/boot-slots.py` import it; `checks/memory-layout.py` compares it with the linker scripts, `apps/os/identity.c`, `platform/a733/platform.c` and the importing tools, and with `--image` places a linked image against it. A planner that writes the linker script from the record is open. |
| What stays fixed | The boot ROM, the monitor and the card format pin boot0 and the launcher, the entry at `0x41000000`, the session at `0x41f00000` and the monitor interval `0x42000000..0x42200000`. Standalone profiles also pin their device pools. |
| Where the application lives | Regions, heap and stacks in the slot 1 area and the upper memory, by the ledger. The image area (text, read-only data, data) above the OS core is open. |
| How the application is mapped | By its own page tables at EL0, as [large-app-regions.md](large-app-regions.md) designs for upper memory. |
| How the image is loaded | The FEL upload and the stage-2 loader write each ELF load segment to the address where it links, anywhere below 4 GiB. A first-stage loader that places data above 4 GiB is not built until a consumer needs it; loading an application as a code region (card speed, relocation, instruction-cache maintenance) waits for a plug-in consumer. |
| Heap, stacks and large regions | Obtained from the region ledger when the application is admitted. While it runs, the application takes more with `ss_memory_acquire`. |
| Hardware bounds | Checked against `include/dma_address_width.h` for each region from the devices the session grants. |

## The memory map

Physical DRAM is `0x4000_0000..0x3_4000_0000` (12 GiB). Application memory is identity mapped: a virtual address equals its physical address, so DMA addresses and cache maintenance need no translation table.

| Range | Contents | Sized by |
| --- | --- | --- |
| `0x4000_0000..0x4100_0000` | boot0 and launcher | fixed |
| `0x4100_0000..0x4200_0000` | OS core, including entry and vectors, OS code and data, linked C heap and session at `0x41f0_0000`. Standalone profiles can reserve a linked device pool or uncached block. | the OS build and fixed addresses |
| `0x4200_0000..0x4220_0000` | monitor, result, contract, boot tables | fixed |
| `0x4220_0000..0x4800_0000` | USB arena, boot assets and the pinned-address window | existing images |
| `0x4800_0000..0x7900_0000` | slot 1 area: the extended layout's `dma32` and `uncached` pools when the image links them, session inputs and outputs, NPU pool, stacks, heap | the ledger and the session tool |
| `0x8000_0000..0x3_4000_0000` | application image at the start of upper memory, then session inputs and outputs, heap and large regions | the linker, ledger and session tool |

The application image area places text, read-only data, and data with BSS on 2 MiB boundaries. The ledger places the heap, stacks, working memory and device allocations in the remaining space. [Application image area](#application-image-area)

The session tool places each input and output: first fit in the window, then the slot 1 area, then the upper memory (`upper_area` of the record, `0x8000_0000` to the installed 12 GiB), and admission checks that it lies in a placement area and overlaps no other. The ledger holds every placed region from `0x4800_0000` up by its address (`apps/os/large.c`), so the heap, the large records, the NPU pool and the stack take what is left.

### Hardware bounds

Each bound comes from [dma-address-width.md](../dma-address-width.md) or a driver check. A region is placed below the smallest limit over the devices its access and the session's devices name.

| Consumer | Bound on a buffer's physical address | Other bound |
| --- | --- | --- |
| CPU at EL0 and EL1 | the installed memory; the 39-bit input range of TCR_EL1 covers 512 GiB | none |
| FEL upload and stage-2 loader | below 4 GiB. The FEL request record has a 32-bit address and a 32-bit length (`struct aw_fel_request` in `fel_lib.c` of the pinned sunxi-tools revision `b92f4ed3`), and `fel.c` takes `uint32_t` offsets. Upper memory is reachable only by code that runs on the board | none |
| GPU | below 2^36 (`platform/a733/gpu_vm_memory.c:7`) | 40-bit GPU virtual addresses |
| NPU | below 2^40 | device addresses are 32 bits, so the tensors of one graph lie in one 4 GiB device span |
| IOMMU masters (display, G2D, codecs, camera) | below 2^34 | IOVA below 2^32 |
| DMA0 | below 2^35 | descriptors below `0xfffff800` |
| xHCI | below 2^34 with 64-bit addressing, else below 4 GiB | none |
| PCIe endpoint DMA (NVMe) | below 4 GiB | none |
| SD and MMC, USB0 | no DMA | none |

The ledger checks each pool against its owner's physical aperture. Owners that can address only the first 4 GiB receive lower memory. Session-controlled device regions follow the same device address limits in the placement tool. [Device owners](unified-memory.md#device-owners)

## Layout record and image loading

The layout record is the single source of the constants in the table above. A host check links the current images with it and compares the section addresses with the build; the linked hello, hello (CPU return) and large-region images are byte-identical to the images built from the earlier constants, including the generated image tables.

The application is linked into the OS image, which is one ELF with several load segments. The runner uploads each segment to its link address, and the stage-2 loader of the card boot copies each extent of a slot to its load address. The FEL upload runs at about 0.55 MB/s ([board-runner.md](../board-runner.md)), so 64 MiB of initialized image takes two minutes. Bss, heap, stacks and regions are not uploaded, and data of that size belongs in INPUT or large regions that the card loader fills at card speed ([large-app-regions.md](large-app-regions.md)).

For the open image area:

- **Segment table.** The runner reads the load segments from the ELF and refuses any that lies outside the extents of the layout record or at or above 4 GiB. The stage-2 loader receives the same list in the slot header.
- **Zeroing.** The OS zeroes bss, the heap, the stack pool and every region it hands out before the application runs, because DRAM keeps the previous contents after a reset.
- **Branch range.** A `BL` reaches 128 MiB. `ld.lld` inserts range-extension thunks for AArch64; a host check links an image with a 200 MiB gap and runs it in QEMU.
- **Data addressing.** `ADRP` reaches 4 GiB from the instruction, so data and bss stay below `0x1_0000_0000`. The heap and large regions are reached through a pointer the OS stores at admission and can lie anywhere.

## Heap, stacks and constructors

The image links a 1 MiB heap (`heap_base` in the record). Beyond it the heap grows from the ledger while the application runs; no declaration sizes it:

- When the C library's `sbrk` runs out, it calls `runtime_heap_grow` (`apps/os/memory.c`), which takes the request rounded up to 2 MiB with `ss_memory_acquire`, read-write and zeroed. It asks first for the extent that starts at the heap's end, so that a heap in the ledger stays one extent. Otherwise it takes an extent anywhere and keeps it only when it lies above the end: newlib's allocator accepts memory above its top that is not contiguous (a foreign `sbrk`) but not memory below it.
- The growth sleeps in the memory service, so it needs the scheduler: before the scheduler runs, the heap is the linked 1 MiB. The allocator's lock is a mutex in the OS image (`runtime/newlib_smp.c`), so sleeping inside `sbrk` is allowed.
- The ledger covers the slot 1 area in every image and upper memory when the decode check passes, so the heap is bounded by the free memory of the image's map, not by a declaration.
- The static constructors of the application and the C library run once, in `runtime_init`, which `os_application_prepare` calls after `os_large_prepare` has attached the heap; no boot code runs the `.init_array`. A constructor runs before the scheduler, so it takes memory from the linked heap.
- The OS gives the main task its application address space at admission. A direct FreeRTOS call from a running task gives the child its creator's address-space tag. The OS calls `os_task_create_static_affinity_set` and `os_task_create_static` take an explicit tag. They carry it through task construction, even if the creator blocks or migrates. The scheduler installs the tag before publishing the task to its owner core. OS services pass a null tag for the kernel table. The SDK's `ss_task_create_static_affinity_set` supplies the application's tag. Application init hooks run before the scheduler, when there is no creator to inherit from. They use the SDK call. A direct FreeRTOS creation from an init hook fails the session with detail `0x7a1`. [OS creation interface](../../apps/os/os-task.h) · [Task admission](../../kernel/scheduler/freertos.c)
- After the init hook, the OS takes the main and GPU peer stacks from the ledger, rounded to 4 KiB pages. A known linked bound sets the minimum. Explicit sizes in the application declarations can raise it. Their virtual addresses start above the installed DRAM identity map. An unmapped page below each stack catches accesses that cross the stack base. The kernel and application share the lower translation-table levels. The kernel root restricts access to EL1 so the scheduler can initialize and inspect the stacks. Admission fails if the stacks and their tables exceed the available ledger or virtual address space.

### Shared OS heap

The OS implements FreeRTOS `pvPortMalloc` and `vPortFree` over the unified ledger. System-information registration can allocate at EL1 before the scheduler starts. The same pointers reach OS services and application tasks after the scheduler starts. EL0 requests that need backing pages go through the memory service. Allocations that fit in a live span use the allocator's free blocks directly.

Both TTBR0 roots map the heap at the same virtual addresses with write-back, read-write and execute-never permissions. The uppermost level-1 slots reserve enough virtual space for one alias per page in the physical ledger span. A page's physical offset in that span determines its virtual offset in the reservation. This leaves the application and service stack ranges in separate level-1 slots and needs no virtual free list. Boot copies the heap's root entries into the application root. A later allocation installs any missing entries in both roots and shares their lower tables.

As the heap grows, the OS takes spans of 4 KiB pages from the ledger and zeroes them before mapping. Free blocks within a span coalesce. When the last allocation in a span is freed, the OS clears its mappings and invalidates every core's translations for both roots before returning the span to the ledger. Empty table pages return to the same ledger after invalidating cached walks. Available ledger memory sets the capacity. [Shared heap implementation](../../apps/os/shared-heap.c) · [Host check](../../checks/os-shared-heap.py)

### OS stack bounds and guards

OS service stacks and their translation tables take ledger memory. Their aliases descend from below the shared heap reservation, with a 4 KiB invalid page below each stack. The kernel root lets services use their assigned exception level. The application root lets only EL1 read or write the service stacks, so exception handling and context switches can reach them. The native EL1 continuation and exception stacks use a separate guarded aperture below the two application-image table aliases. Each stack's backing resides in protected monitor memory and is absent from the Non-secure identity map. The host walk checks each core's alias, permissions and guard. `SUNSTONE_A733_OS_STACK_WATERMARK` fills the eight mapped stacks and records each core's deepest changed word in the CPU-return report.

In that diagnostic build, admission uses the hardware address-translation instruction to verify the mapped task stack and the guard below it. The translation check runs before the task starts and leaves its stack untouched.

The native build reads the compiler's `.stack_sizes` records and traces the linked call graph from each registered task entry. Callback registrations and dispatch sites emit declarations into a non-loaded ELF section. The analyzer uses those declarations to resolve indirect transfers. The host checks compare declared callback types against Clang KCFI analysis builds and take frame sizes from the shipping ELF. The image builds newlib stream cleanup, locale dispatch and formatting with frame records and linked callback declarations. For other linked routines without a frame record, the analyzer verifies stack adjustments in machine code. It adds the port's context save, TLS template, alignment and overflow sentinel to a complete bound. The linked size feeds the guarded allocator. The per-image `task-stacks.json` names the longest path or the unresolved transfers for each task. The host check rederives the sizes and compares them with the stored values. It requires complete task proofs in the checked GPU, SSH, latency, video, USB class, storage and Bluetooth HID images. [Native stack check](../../checks/os-task-stacks.py)

Secondary idle uses 896 bytes in an image without task TLS, including 48 bytes of call frames and 816 bytes of context. The GPU lifecycle and SSH images use 3,856 bytes for primary idle.

The GPU lifecycle image proves all 29 task and idle paths. The main task, GPU peer and GPU worker require 16,224, 15,184 and 18,560 bytes. The peer declares a 4 KiB minimum. Admission uses the larger linked bound. The NPU bootstrap, client, worker and power owner require 4,416, 12,960, 4,208 and 3,584 bytes. DMA bootstrap and worker use 4,096 and 10,320 bytes. The G2D, audio and thermal tasks use 13,216, 4,032 and 5,472 bytes. The supervisor uses 3,984 bytes, the radio owner 15,600, the radio client 7,504, the memory service 3,936 and each returning CPU terminal 2,368. The board PMIC and Type-C tasks use 9,376 bytes each. USB0 uses 4,032 bytes. Board power, I²C, serial, HIO and RTC use 4,000, 9,216, 9,200, 9,296 and 4,704 bytes. The loader uses 4,912 bytes, or 5,552 in the SSH composition with SD write support. The pin driver sizes its acquire and release frames from one mask per implemented bank.

The SSH shell image with SD write support proves all 30 statically registered task and idle paths. The SSH task uses 36,640 bytes including ML-KEM, file commands and SFTP, so it maps nine 4 KiB pages with a guard. The SSH file worker and SD owner use 12,912 and 13,104 bytes, respectively. Each maps four pages with a guard.

The MicroPython service takes its guarded stack from the SSH configuration when the service starts. The interpreter checks its C stack against that span while evaluating scripts. The dynamic VM and GC paths do not have a complete static bound. The RAM-only SSH run measured 10,704 bytes with 16 nested Python calls and a collection after allocating 256 strings. The fixture grants 32 KiB plus one guard page. If task admission fails, the stack pages and empty translation tables return to the ledger. [Board evidence](../evidence/application-memory-layout.jsonl)

The fixed USB host uses 14,816 bytes in the GPU and SSH images. The host with storage, serial and camera classes uses 17,968 bytes and maps five pages above its guard. The native hosts submit control requests asynchronously. The xHCI dispatcher blocks reentrant loss notices while delivering a notice. Enumeration completes the address-setting transfer before closing the provisional device. During teardown the invalidated address prevents a second close on the same stack. In the multi-class host, synchronous class completion advances the interface ordinal within the device's declared interface table.

The video decoder and encoder workers require 14,320 and 13,104 bytes. The linked application paths in the storage-write, storage-filesystem and Bluetooth HID images require 9,056, 9,136 and 6,640 bytes. The latency image uses 9,456 bytes for the application task, 4,032 for primary idle and 976 for passive idle. Its bound includes the newlib formatting and stream cleanup paths.

The linked graph accounts for recursion on three scheduler paths. The API-mask assertion runs with that mask already raised (`kernel/scheduler/freertos.c:548`), so a nested query returns before the assertion. The failure claim publishes `failing` before calling the pre-scheduler terminal (`apps/os/cpu-return.c:219`), which prevents a second claim. Newlib reclamation can run more scheduler cleanup (`kernel/scheduler/freertos.c:2772`). Each active destructor has cleared a distinct pending bit whose registry slot remains reserved until the destructor returns. The linked completion table bounds the number of active destructors. Primary idle, the SSH owner and tasks whose only task command suspends execution cannot create a deferred deletion obligation. Their stack proofs exclude the corresponding wait and recursive cleanup.

A linked report marks any registration that still has an unresolved transfer. The guarded allocator uses the declaration supplied by that registration until the image has a complete proof. The gate rejects such a fallback in the compositions listed above.

The EL1 continuation and exception stacks use 1,008 bytes for single-IRQ context saving with FP state and 480 bytes with FP saving disabled. The SVC dispatcher reserves 224 bytes before calling C. The shared self-delete SVC can yield with a live C frame on SP_EL1 (`kernel/scheduler/freertos.c:3567`). The GIC nesting limit therefore leaves that path unbounded. The eight guarded 32 KiB reservations have measured depths from the GPU and SSH board runs below. These depths describe the exercised workloads. [Board evidence](../evidence/application-memory-layout.jsonl)

| Image | Core 0 | Core 1 | Core 2 | Core 3 | Core 4 | Core 5 | Core 6 | Core 7 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| GPU lifecycle | 10,520 B | 992 B | 1,472 B | 1,472 B | 992 B | 992 B | 992 B | 992 B |
| SSH shell | 10,520 B | 2,656 B | 2,000 B | 2,000 B | 2,048 B | 2,048 B | 1,520 B | 1,520 B |
| SSH with MicroPython | 10,520 B | 1,520 B | 1,472 B | 1,472 B | 1,520 B | 1,520 B | 992 B | 992 B |

The primary and secondary EL3 entry stacks start before translation, where a guard PTE cannot protect the physical addresses. The primary reserves 16 KiB and each secondary reserves 4 KiB. Their linked startup and assembly transitions lack a complete static bound. The returning GPU and SSH diagnostics measured up to 2,960 bytes on the primary and 552 bytes on each secondary. The EL0 fault-return path uses a dedicated 2 KiB emergency stack per core. The normal-return watermark does not exercise it. [Board evidence](../evidence/application-memory-layout.jsonl)

The optional background-load tasks, control measurement consumer and per-core control measurement tasks keep linked stacks. These tasks are created by the running application and inherit its address space. Their guard mapping and stack bounds remain open.

## What EL0 reaches and what changes in the tables

**Per-application tables.** `app_space_build()` copies the kernel's level-1 table and gives the application's regions EL0 access. Slots 2 and above map as 1 GiB blocks where a slot is one region's, or as 2 MiB blocks where a gigabyte is shared. Slot 1 (`0x4000_0000..0x8000_0000`) is built from `base_l2`, the kernel's 512 level-2 entries (`include/app_region.h`). Each application gets its own copy of slot 1's level-2 page (4 KiB) that keeps the kernel's 64 EL0 blocks below `0x4800_0000` unchanged and rewrites the blocks at and above from the application's extents, so the uncached block at `0x41c0_0000`, the device pools and the monitor interval keep their attributes; a host check compares them entry by entry.

**Permissions.** Text is EL0 read-only and executable (UXN clear, PXN set), read-only data is read-only and non-executable, and data, heap, stacks and regions are read-write and non-executable. Every entry is non-global, as in [large-app-regions.md](large-app-regions.md). The context switch hook writes TTBR0 when the incoming task belongs to another application.

**Boot tables.** `platform_init()` maps `0x4800_0000..` and above for EL1 only, from the `dram_map` list of `platform/a733-smp-cached/memory.c`, when the decode check passes: level-2 blocks below `0x8000_0000`, 1 GiB blocks from there. Application functions that run at EL1 (`dram_nsi_worker` and `dram_qos_worker` in `apps/os/application.c`) need the application text mapped read-only and executable at EL1 as well; that belongs to the open image area. The kernel's slot 1 level-2 page covers `0x4800_0000..0x8000_0000` and slots 2 to 12 are 1 GiB blocks, so the boot tables gain no page and stay within `0x421f_0000..0x4220_0000`.

**EL3 tables for the normal-return terminal.** The EL3 level-2 table covers `0x4000_0000..0x8000_0000`. `platform/a733-smp-cached/memory.c` gives the EL3 level-1 table a 1 GiB block for each gigabyte that holds a work or output region, only where the boot's decode check passed. The terminal (`apps/os/return-terminal.patch`) reads that block for an address from `0x8000_0000` and applies the test it applies to a level-2 block (NS, write-back, inner-shareable, access flag), cleans the region and parks on a block the tables do not map that way. The EL3 publication of the identity step (`platform/a733/cpu_coherence.S`) accepts the installed memory.

**DRAM decode check.** The check runs at EL3 with the MMU off over the ranges `platform.c` lists, so every address the application can use has passed. It never runs after boot, so a run-time request draws only from checked memory. If a range fails, the ledger omits it and an image that needs it fails at admission with a message that names the range.

**CPU-return backup and restore.** Extents come from the layout record, and the runner's reach is the FEL reach of 4 GiB. The backup list holds the uploaded inputs and the image's USB pool (`backup_regions` in `apps/os/host.py`). An extent that reaches or passes 4 GiB is refused for a preserving run, with a message naming the extent and the reach. `tools/board_images.py` estimates the transfer of a preserving plan as two passes of the preserved bytes at the recorded FEL rate (550 kB/s); the runner prints the estimate before the backup, and `tools/board.py submit --preserve-budget-s N` refuses a plan whose estimate exceeds N seconds. A development run makes no preservation claim and transfers nothing. `checks/runner-preservation.py` covers the reach, the scratch attribute, the estimate and the budget; six mutations of the runner each fail it.

The OS takes device pools from the ledger using declared lease capacity, cache policy and each master's aperture. A non-cacheable pool occupies whole 2 MiB chunks with a consistent mapping policy. Standalone board and device profiles bypass OS admission and use their linked reservations. [Device owners](unified-memory.md#device-owners)

## NPU pool and GPU buffers

| | Memory | Who maps it | What contains the device |
| --- | --- | --- | --- |
| NPU pool | The largest extent the NPU can address inside one 4 GiB physical window, reserved from the ledger when the application is admitted and trimmed to what the runtime places (`os_npu_pool_prepare`, [unified-memory.md](unified-memory.md)). It belongs to the application. | The CPU: the application's own tables map it read-write at EL0. The NPU: the page tables the runtime builds over the placed regions. | The NPU MMU: only the regions mapped for the NPU's page tables are reachable by it. The OS publishes the range for the return (`apps/os/device-ranges.h`). |
| GPU buffers | Session inputs and outputs that the GPU accesses, 2 MiB aligned, in the window, the slot 1 area or the upper memory | The CPU: a GPU-written region has no writable alias (EL1 read-only blocks) and an application sees it through its own space. The GPU: only through its own MMU, one mapping per lease (`platform/a733/gpu_queue.c`) | The GPU MMU maps the leases the application asked for, rounded to 2 MiB; the admission refuses a region that overlaps the image, the device pools or another lease and one that is not identity mapped write-back |

The GPU admission accepts any 2 MiB aligned region below 2^36, so GPU buffers take their placement from the session tool and the ledger.

The NPU pool has no build parameter and no link-time symbol. The EL3 tables map every DRAM block that the decode check passed, and the return cleans the ranges that the OS published, so the pool can be anywhere the ledger has memory. `checks/npu-pool-isolation.py` builds the tables with the production memory layer at several pool placements, including one above 4 GiB, walks them with an independent walker over the whole 32-bit device space, and requires exact translations, permissions and unmapped guard pages.

## Memory requests while the application runs

```c
enum { SS_MEMORY_READ = 1, SS_MEMORY_WRITE = 2 };
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base);
int ss_memory_release(void *base);
```

`ss_memory_acquire` takes `bytes`, rounded up to whole 2 MiB blocks, from the ledger. It zeroes the memory and maps it
in the application's tables with the access asked for, read or read-write. The address is also the physical address.
`ss_memory_release` gives back memory that `ss_memory_acquire` returned. Both return `SS_MEMORY_OK` or a negative
status (`include/sunstone_app.h`).

The work needs EL1: the ledger's metadata, the zeroing through the kernel's mapping and the TLB invalidation. Like the
other `ss_*` calls, these are plain calls at EL0. Each one puts its request on the caller's stack, links it into one
list and wakes the EL1 memory service task (`apps/os/memory.c`). The caller then sleeps on its request notification
index. The main task sleeps in its OS wait, which the supervisor counts as blocked until the session ends: the work
waits on no device and is bounded by the memory it zeroes. The service runs on the service cores at the lowest priority
above idle, so zeroing delays no other service. These are setup and teardown calls, not calls for a control loop.

**Ledger.** The unified ledger (`include/umem.h`) already takes its entry storage from the memory it manages, so a
run-time request needs no storage sized at build time. A request fails with `SS_MEMORY_NO_SPACE` only when no free
extent of the size exists. The extent is 2 MiB aligned; a request of 1 GiB or more is placed on a 1 GiB boundary when
one is free, as the ledger places every such request (`alloc_locked` in `kernel/umem/umem.c`), which keeps large gaps
whole. The space maps run-time memory with 2 MiB blocks either way. The board run's 1 GiB extents lay at `0x8000_0000`.

**Table pages.** Admission builds the space with its own level-2 page for every gigabyte the kernel maps
(`APP_SPACE_PRIVATE_TABLES` in `include/app_region.h`). The exception is a gigabyte that one of the application's
regions covers whole, which stays one 1 GiB block. That is at most the 13 pages the space could need before. A request
therefore never replaces a table descriptor, whose old value other cores' walks may have cached. It changes only
block entries of pages the space owns. The pages are registered with the cache-policy tables as before, so a chunk
conversion keeps them in step.

**Mapping.** The application's space is a CPU space of the ledger (`umem_map`, `space_ops` in `apps/os/large.c`).
`app_space_set_access` (`kernel/appmem/app_region.c`) gives EL0 access to the extent's blocks, or takes it away. Every
block is checked before the first store: a grant needs the kernel's EL1-only block, a removal a block with EL0 access.

**TLB invalidation.** A grant changes valid entries, not invalid ones, because every space maps all of DRAM at EL1. The
block was the kernel's EL1-only block, and an EL1 access through the space (an interrupt handler on a core that runs
the application, for example) can leave that entry in a TLB under the space's ASID. The architectural rule that a
translation which faults is never cached does not cover this: the stale entry is valid and denies EL0 with a permission
fault. `checks/app-region.py` shows the stale denial in its TLB model. Each grant and each removal therefore ends with
one `TLBI ASIDE1IS` and `DSB ISH`. That form was measured in the soaks below and allowed up to 1,000 per second; it
reaches every core, so no record of the application's cores is needed. A release removes the access, invalidates and
only then returns the extent to the ledger (`umem_free`), so no other owner gets memory that a stale entry still maps.
The requesting task executes an `ISB` before it returns from the call.

**What a release accepts.** Only memory that `ss_memory_acquire` returned has the ledger's record of a mapping in the
application's space. The heap, the stacks, the session's inputs and outputs and the NPU pool were placed at admission and have
none, so their release is refused with `SS_MEMORY_NOT_OWNED`.

**Zeroing.** The service zeroes the extent and cleans it 2 MiB at a time, outside the ledger's lock, before it maps it.
The ledger's zeroing hook stores 8 bytes at a time (`umem_maintain_el1`). On port 3-3 (`apps/memory-acquire`, entry
`1796764520102396469-ade1feb4` in [application.jsonl](../evidence/application.jsonl)) a whole acquire, which is the zeroing,
the clean, the mapping and the two wakes, took 198 to 200 ms for 1 GiB and 50 ms for 256 MiB, 5.4 GB/s, from a Cortex-A76
task and from a Cortex-A55 task alike, because the service core does the work. The first acquire of that session, 256 MiB,
took 143 ms (1.9 GB/s) because the application timed it before the CPU clock grant had been applied. With the application
waiting on `ss_clock_ready` first (entry `1796770395348150736-41848b50`), all four acquires took 50 or 200 ms (5.36 to
5.38 GB/s). A release took 20 µs for 256 MiB and 33 µs for 1 GiB.

### Real-time cost of the broadcast invalidation

`TLBI ...IS` is broadcast to every core of the inner shareable domain, and the receiving cores stall their translations until it completes. The robots run control loops above 1 kHz with a highest-priority wake latency target of 10 µs or less and a control-path jitter target of 5% of the period, so the design limits when one can be issued:

- **When one can happen.** Only inside `ss_memory_release()` and `ss_memory_acquire()` calls of the application itself, executed by the service task. No interrupt handler, context switch, driver, fault handler or timer issues one. A context switch writes TTBR0 and needs no invalidation because every entry is non-global and carries an ASID. The static path (regions granted before the main task starts) issues none after boot.
- **Never on a hot path.** An application's control loop acquires its memory before it enters the loop and releases it after it leaves.
- **One per call.** Acquire and release each issue one `TLBI ASIDE1IS` (see "TLB invalidation" above). The earlier plan assumed acquire needs none because its entries would be invalid; they are valid EL1-only entries. It also preferred a deferred or local invalidation on release. The broadcast form needs neither a reserved extent nor a record of the application's cores, and the soaks below allow it.
- **Measured.** Soaks of 25 s on port 3-1 run the mimus recognition on eight workers with the control path at 10 kHz on core 4 (250,000 periods per soak) and an OS task on core 5 that issues 1,000 invalidations per second (`SUNSTONE_TLBI_ISSUER`, `apps/os/tlbi-issuer.c`; forms 1 `TLBI VAE1IS`, 2 `TLBI ASIDE1IS`, 3 `TLBI VMALLE1IS`). The page and ASID forms raise the control path's maximum latency from 3.33 us (no task) to 3.54 us at most, and the 99.99th percentile stays within 0.5 us. The all-entries form gave one soak of six at 5.62 us with a jitter of 5.38 us against the 5 us bound, which the data neither tie to the invalidation nor exclude. The page and ASID forms are therefore allowed as the fallback of the release protocol up to 1,000 per second; the all-entries form is not used. The record is `application-memory-layout-tlbi-soaks`. The earlier latency-diagnostic runs (issuing core waits at most 9.8, 8.6 and 6.8 us) could not resolve a few microseconds. Unmeasured: 100 per second, invalidations of entries the receiving cores use, and receivers on the Cortex-A76 cores.

**Fragmentation.** The mapping stays identity, because device DMA uses physical addresses. A request therefore needs contiguous physical memory. The ledger places a request of 1 GiB or more on a 1 GiB boundary when one is free, which keeps large gaps whole. A request that fails for fragmentation returns `SS_MEMORY_NO_SPACE` and does not report the largest free extent. If fragmentation shows in practice, the remedy is to separate virtual from physical addresses for CPU-only memory (discontiguous 2 MiB extents at consecutive virtual addresses). Memory that a master reads or writes stays identity mapped, or is reached through IOVA mappings by the masters behind the IOMMU (display, G2D, codecs, camera). Masters without an IOMMU (DMA0, xHCI, the PCIe endpoint, and the NPU aside from its own MMU) need physical contiguity or a per-transfer scatter list. This step is not scheduled.

## Qualified runs

| Run | Figure | Record |
| --- | --- | --- |
| Heap from the ledger, 1 GiB heap at `0x8000_0000`, modes 0 to 3 | mode 3 returns the expected 128-byte result | `application-memory-layout-heap-modes`, `1793650900758260472-be096b75` |
| Preserving run, regions in the slot 1 area | 44,040,192 bytes backed up, estimate 160.1 s under a 240 s budget, scratch region left out | `1793652142808675717-ffd657dd` |
| Preserving run, regions above 2 GiB | same plan at `0x88000000`, `dram_restored` true | `1793670225972455043-c4f45b62` |
| NPU graphs with the pool at `0x78600000` | seven graphs `match` | `1793665683000181061-de31a526`, `1793668814201417903-92757416` |

The records are in [the evidence file](../evidence/application-memory-layout.jsonl).

## Application image area

Status: **implemented and checked on the board** for card boot and run-time memory acquisition. The application area lifts the core image's limit on application text, read-only data and writable allocations. The Mesa Vulkan driver is a consumer with about 12 MB of text ([gpu-vulkan-on-board.md](gpu-vulkan-on-board.md)). Running the static constructors and the init hook at EL0 before setting PXN on application text remains open.

**Why the code cannot grow in place.** The OS core lies between addresses that the boot chain and the tools name: the entry at `0x4100_0000`, the uncached block at `0x41c0_0000`, the session at `0x41f0_0000` and the monitor at `0x4200_0000`. Code, read-only data, data, bss, heap and device pool share the 12 MiB below the uncached block. Code that is 12 MB long does not fit there with anything else, whatever the length of `CODE`.

**Where it goes.** The application's text, read-only data, data and bss leave the core and form one area that starts at `0x8000_0000`, the first byte of the upper memory. Text comes first, then read-only data, then data and bss, each starting on a 2 MiB boundary, because the CPU tables give one access per 2 MiB block. The area ends at the end of the application's bss rounded up to 2 MiB; the link alone sets its size, and three partly used blocks waste less than 6 MiB. The OS, FreeRTOS and the C and C++ libraries stay in the core, which keeps its addresses. The base is fixed because the FEL upload and the card's stage-2 loader write the segments before any OS code runs, so the link must name the address. `0x8000_0000` lies above every fixed range of every image profile, including the extended pools that end at `0x7900_0000`. It lies below 4 GiB, which the FEL request and the stage-2 loader require. It lies within the 4 GiB that `ADRP` reaches from the core. Calls from the area to the OS, about 1 GiB away, exceed the 128 MiB of `BL`, so `ld.lld` inserts a range-extension thunk on each such call; calls within the application stay direct. Application memory stays identity mapped: virtual address equals physical address.

**How the link places it.** The image links the objects from the application's `SOURCES` as `libsunstone-app.a`. The core contains the OS services listed in `LIBRARIES` ([application ABI](app-abi.md)). The OS link script (`apps/os/sealed-link.patch`) places the archive's input sections in `.app_text`, `.app_rodata`, and `.app_data` with `.app_bss`. It defines `__app_image_start` and `__app_image_end` around them, `__app_rodata_start` and `__app_data_start` at the starts of the second and third parts, and `__app_bss_start` and `__app_bss_end` around the bss. The program headers describe the executable, read-only and writable spans.

### Application link limit

The application starts at `0x8000_0000`. Its link region ends at 4 GiB, the address ceiling of FEL and the card loader. The linker places each permission class on the next 2 MiB boundary and rounds the area end to the same boundary. The segment sizes come from the application's objects. The lower image still has a bounded address range because the entry, the uncached pool, the sealed session and the monitor occupy fixed addresses.

The host check links an application archive containing 12 MiB of text through the native OS linker script. It verifies the executable, read-only and writable spans from the program headers, places a session allocation above them, and rejects a span that crosses 4 GiB. [Memory protection](../memory-protection.md#application-image-blocks)

**How the loaders and the session learn the size.** No tool holds a length. Each reads the image's `PT_LOAD` segments: it uploads or copies `p_filesz` bytes to `p_paddr`, and reserves `p_memsz` bytes there.

- **Board runner.** `tools/board_images.py` accepts a segment in the record's extents or in `[0x8000_0000, 4 GiB)`. The backup of a preserving run (`apps/os/cpu-return-host.py`) covers the segments as well as `image_ram`.
- **Card boot.** A slot carries, besides the image below `0x4700_0000` and its assets, at most one extent of kind 3 for the area, loaded inside `[0x8000_0000, 4 GiB)` ([boot-slots.md](../boot-slots.md)). Its bytes run from the first area segment to the end of the last one's file bytes, and the gaps between the parts are zero; the image's start-up zeroes the bss. `flat_area` in `apps/os/card.py` builds it from the program headers, `tools/boot-slots.py plan --area` places it, the stage-2 loader copies it (`extent_valid` and `dma_range` in `boot/a733/stage2/loader.c`), and the runner's boot-once check (`boot_once_slot` in `tools/board_images.py`) requires the slot to name the submitted image's area. This support lands as step 2b, before step 3, so that card boots keep working once images have the area.
- **Session tool.** It places inputs and outputs in the upper memory above `__app_image_end`, read from the image.
- **OS.** It reads its own symbols, which are weak, so an image without the area has none. At boot, `ledger_prepare` (`apps/os/large.c`) takes the area from the ledger as one kernel extent with no access, before any other allocation, so no allocation can take it and no space maps it differently from the kernel. The boot code zeroes the bss with the image's own bss (`platform/a733-smp-cached/start.S`), and the startup publishes the area as it publishes image RAM (`platform/a733-smp-cached/continue.c`).

**How the MMU maps it.** The table builder (`area_tables` in `platform/a733-smp-cached/memory.c`) maps each level-1 slot that the area occupies with a level-2 table of 2 MiB blocks from boot, and maps the area as it maps the image's own text, read-only data and RAM blocks today:

| Part | Kernel table, and every space |
| --- | --- |
| Text | read-only at EL1 and EL0, executable at both |
| Read-only data | read-only at EL1 and EL0, execute-never |
| Data and bss | read-write at EL1 and EL0, execute-never |

Kernel code runs in every task at EL0 and in that task's space. A service task that wakes an application task links that task's FreeRTOS list item in the application's BSS, so every space needs write access to the data. The latency diagnostic's scheduler hooks execute application code at EL1 from the first task creation. The static constructors and init hook also run at EL1 before the scheduler (`os_application_prepare` in `apps/os/application.c`).

The two area tables live with the kernel tables. EL1 accesses them through the last two pages of the alias block (`include/os_memory_tables.h`). Each core flushes them and includes them in its checksum (`platform/a733/cpu_coherence.S`). The ledger adopts the tables through `umem_policy_adopt`, and the space builder keeps their application image blocks through `app_region_image_block`.

`checks/kernel-xn.py` walks the area's permissions and `checks/qemu-os-boot.py` exercises it through startup and allocation. The slot checks verify that stage 2 can load an area extent and that the boot runner binds it to the submitted ELF. The board evidence covers a stop-on-finish card image on port 3-1 and the relocated `apps/memory-acquire` image on port 3-3. [Card boot evidence](../evidence/card-fel-recovery.jsonl) [Application evidence](../evidence/application.jsonl)

The cost is upload time: the FEL upload carries 0.55 MB/s, so 12 MB of application text adds about 22 s to every FEL run. A card boot reads it at card speed.

## Limitations and open work

1. **Application image area** (text, read-only data, data above the OS core): renamed application sections, a `layout.ld` produced from the record by a two-link build, boot-table text mapping at EL1 and EL0, stage-2 loader extents and thunk checks for the real size. Board run: a returning image whose text is 40 MiB, run to a normal return, with an EL1 call into the text.
2. **Run-time requests** (`ss_memory_acquire`, `ss_memory_release`): done. Checked on the host (`checks/app-region.py`), in QEMU (`checks/qemu-os-boot.py`, the `memory-` cases) and on port 3-3 by `apps/memory-acquire` (entry `1796764520102396469-ade1feb4`; see "Zeroing" in the section on memory requests).
3. **Stack pool**: worker stacks from the ledger with a guard block below each.
4. **Planned checks** for the open items: `checks/memory-layout.py` equality of the record with the constants for every image and equal section sizes between the two links. Then `qemu-os-boot.py` with a 100 MiB text; a 256 MiB INPUT at `0x5000_0000` uploaded by FEL whose EL0 checksum equals the host's; one NPU graph from a 96 MiB pool above `0x4800_0000` with output equal to the 48 MiB pool run.
5. **Decode check coverage.** The check proves linear decode, not that the memory firewall passes Non-secure accesses or that no other master writes. A bus error resets the board through the watchdog.
6. **FEL address width.** The protocol limit is verified from the pinned tool source; the runner refuses higher addresses.
7. **Upload time.** An initialized image above tens of megabytes costs minutes per run at 0.55 MB/s.
8. **Start-up order.** A static constructor that calls `malloc` before admission refuses the application at admission (QEMU case `heap-after-early-sbrk`); the constructors run after the heap is attached, so only another caller of `sbrk` before admission still refuses it.
9. **Stale memory.** Every extent handed out must be zeroed, and boot-time zeroing of the heap and bss has to be measured against the supervision window.
10. **EL1 execution of application text.** The kernel tables must map it, and the application's EL1 worker functions have to be listed in the layout record.
11. **Fragmentation** of an identity-mapped space: a long-running application can fail a large request that enough free memory in total could serve.
12. **ASIDs.** The pool hands out 255 and never returns one ([large-regions status](../status/large-regions.md), items 7 and 8); release of an application space is out of scope.
13. **Real-time cost of invalidation:** measured at 1,000 per second from a Cortex-A55 core (above). Open: 100 per second, invalidations of entries that the receiving cores use, and receivers on the Cortex-A76 cores.
