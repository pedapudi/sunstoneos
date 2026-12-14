# DMA service buffers remain reserved for the image lifetime

The native DMA pool constructor binds the existing DMA0 service to linker-owned
write-back memory, the common clock registry, the common register mutex and the
physical counter. It prepares fixed RAM-copy jobs for an admitted subset of the
controller's sixteen channels. Hardware operation remains unqualified.

The reusable constructor is in
[platform/a733/dma_pool_session.c](../platform/a733/dma_pool_session.c), with its
contract in [a733_dma_pool_session.h](../include/a733_dma_pool_session.h).
The deleted copy application (`apps/dma-copy/main.c`, [record](history/dma-copy-application-20261213.md)) selected every admitted channel, ran one copy per channel, checked the copied
bytes and untouched padding, reaped each result, closed each channel and suspended.
The service and its resources remain allocated afterward.

## Each job owns complete descriptor and data pages

Construction acquires one parent allocation from the actual write-back pool.
Each job receives three disjoint 4 KiB pages: hardware descriptors, source data
and destination data. The native policy contains separate banks for those roles.
The service adapter admits only a complete registered page with its canonical
CPU address, physical address and role. Adjacent accelerator allocations,
partial-page mappings and altered physical addresses are refused.

The allocation retains its actual owner, slot, generation and complete extent.
Its allocator state becomes `DEVICE` before native adapter construction.
Every device callback checks the permanent parent record and the single admitted
session identity. The adapter uses the existing native address-translation and
cache-maintenance instructions. Its MMIO callbacks require the actual privileged
service worker and completed startup.

The parent never returns to the allocator. Successful completion, result reaping
and channel closure govern a job's buffer access, while the parent remains
`DEVICE`. The controller must observe its stop and drain conditions and complete
destination cache invalidation before the service reports a result. The client
consumes a successful result before submitting `REAP`.

An uncertain drain keeps the controller transfer and service buffer hold live.
The client must not inspect that destination or reuse its pages. A constructor
failure after allocation marks the parent `RETAINED`. Later faults preserve its
permanent `DEVICE` reservation without mutating allocator state.

## Boot construction precedes concurrent use

Call the constructor once at EL1 during serialized primary boot, before the
scheduler releases application tasks. The actual image mapping must already be
established on every participating CPU. All pool allocation and state mutation
occur during this interval. Later readers inspect one permanent slot that has
no writers; they do not invoke allocator APIs concurrently.

The session, callback state, borrowed counter, clock registry and register locks
must retain platform lifetime. They remain private and immutable after
construction, except for their documented owner transitions. Session copies and
changed lease identities are refused. These checks detect accidental misuse;
the current shared EL0 mappings do not isolate arbitrary memory corruption.

The constructor checks identity translations for its inputs and private state,
and excludes the pool from all such storage. Service protection also excludes
the rest of the image and the secure monitor reservation. Other device pools
receive no DMA mapping authority. The complete native mapping, boot image
reservation and absence of aliases remain platform prerequisites.

The designated bootstrap task runs the actual DMA startup state machine. It
borrows the image's common providers, obtains the real DMA0 clock lease and
performs register operations under the shared mutex. Activation requires the
existing authenticated startup callback. A bounded startup deadline includes
activation contention. Only the bootstrap and service worker receive EL1t
through `a733_dma_pool_task_privileged`; application clients remain EL0.

The acquired clock token remains private and permanently held. After activation,
the worker reads the actual atomic counter, registry and register-lock fault
indicators before each device or cache operation. An observed fault publishes a
failed session and invokes the nonreturning fatal handler, preserving every
allocation and active transfer. It performs no token-status retries or device
operations after observing failure. Ordinary registry contention does not alter
the permanent token or interrupt this bounded check.

## The copy image was deleted

A standalone copy image (`apps/dma-copy`) once composed this constructor with a
fixed handoff, an EL0 copy client and USB observation. It never ran on a board
and was deleted on 2026-12-13 with the board session; its platform inputs, USB
observation and host command are in [its record](history/dma-copy-application-20261213.md).

## Capacity and remaining hardware work

The maximum sixteen-job layout consumes 48 pages, or 192 KiB. Existing prepared
NPU and GPU sessions consume 399 write-back pages, leaving 113 pages in the
initial 512-page pool. Adding all sixteen copy jobs leaves 65 pages, or 260 KiB.
A real CE session consumes another page. These figures describe allocation
capacity; they do not establish safe concurrent device execution.

One 640-by-480 NV16 camera frame requires 600 KiB. Full concurrent camera, video,
DMA and accelerator workloads therefore need additional qualified DRAM
reservations. This constructor does not expand memory capacity or infer the
board's usable DRAM from its advertised size. It explicitly refuses a pool
outside the initial image reservation until that profile's protected-image
ranges are integrated.

The RAM-copy profile uses finite RAM transfers on DMA0. The I2S constructors,
`a733_dma_pool_session_stream_init` and its supervised variant, register I2S0
period rings with the same service owner: for each direction one descriptor page
and two to eight period pages, each admitted only for its own memory role and
the matching FIFO route. A duplex profile registers one such bank per direction
on two channels. A stream session's `ram_channels` add RAM-copy jobs on further
service channels after the stream's: one descriptor page each after the stream's
allocation, and a source and a destination page each in the backing's data
span. The stream and the copies then share one worker and DMA0's one interrupt
line, which the OS uses in every image: the audio service's pool carries the DMA copy service's channels (apps/os/audio.c, dma.c).
The same catalogue serves finite and hardware-linked cyclic
stream profiles, and the controller implements cyclic transmit and receive. The
I2S stream driver disables its DMA requests before any DMA drain. DMA1,
interrupts, IOMMU operation and wider peripheral modes remain part of the
[DMA scope](dma.md). Physical cache coherence, descriptor
fetches, bus completion, external-user exclusion and recovery need board evidence.

## No composed execution check remains

No host check builds a two-core FreeRTOS image with the actual linker pool,
native address translation, cache operations, counter, clock registry, shared
locks, startup, controller and copied-job service, so these behaviors have no
composed host execution:

- One channel completes a copy and returns its buffer through the result/reap
  protocol.
- A second channel retains a busy condition after disable and preserves its
  transfer and destination ownership.
- Adjacent allocations, full-page role mismatches, lease/copy conflicts and a
  missing startup authority are refused, and the constructor performs no MMIO.
- After activation retains the clock registry, the next worker operation fails
  before further DMA or cache work and preserves the uncertain channel's
  transfer and buffer hold.

The production application entry and constructor compile with the cached
eight-core configuration and retain the unresolved real handoff and platform
guard requirements. Neither the native image, A733 cache coherence nor physical
DMA completion is qualified, and no board or performance operation has run.

The recorded results of the removed host checks are in [the evidence record](evidence/dma-pool-session.jsonl).
