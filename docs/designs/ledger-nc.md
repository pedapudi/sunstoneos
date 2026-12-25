# Non-cacheable device memory from the unified ledger

Status is **implemented, host-tested, and board-qualified for cache-policy conversion and mismatched-attribute aliases**. On board 3-1 (`apps/nc-qualify`, record `1797183530912073036-38c97390`), eight buffers converted from chunks filled with dirty write-back poison read zero, retained their patterns across a 64 MiB cache eviction sweep, and read back identically from Cortex-A76 and Cortex-A55 cores. Linked instruction models verify conversion, cache maintenance, Translation Lookaside Buffer (TLB) invalidation, and USB payload aliases. The USB ledger-backed memory path still awaits a board run ([records](../evidence/ledger-nc.jsonl)).

This design builds on AArch64 stage-1 page tables, cache maintenance, and the [unified memory ledger](unified-memory.md).

## Free chunks change policy before allocation

`os_owner_memory(..., OS_MEMORY_DEVICE)` allocates zeroed Normal Non-Cacheable (NC) memory, and `os_owner_memory_below()` restricts physical addresses below a device's DMA limit (4 GiB for USB). The ledger retains ownership until OS stop, while child allocators keep their drain and loan-release rules.

`convert_range` in `kernel/umem/umem.c` claims wholly free 2 MiB chunks under the ledger lock, releases the lock during conversion, and refiles converted chunks under the lock. Releasing the lock avoids stalling wakes on other cores. Converting one chunk took up to 105 µs on core 0. Holding the kernel critical section raised worst-case cross-core wake latency to 175–184 µs across three `SUNSTONE_LATENCY_NC` runs, whereas releasing it kept wakes at 46–58 µs (matching zero allocation load). Callers must never hold the ledger lock or an enclosing critical section. `ledger_convert()` refuses chunks outside the admitted map, chunks containing any live allocation, or chunks covered by a private application level-1 block.

Each conversion executes five break-before-make steps.

1. Clean and invalidate every cache line through the old Write-Back (WB) mapping with `DC CIVAC` before changing any descriptor.
2. Clear the valid bit in every kernel and private application descriptor covering the chunk.
3. Execute `DSB ISH`, `TLBI VAAE1IS` (all Address Space Identifiers, ASIDs), `DSB ISH`, and `ISB`.
4. Write the new NC descriptors and execute `DSB ISH` and `ISB` (plus descriptor cache cleans in uncached-walk builds).
5. Publish the chunk's updated ledger policy and fulfill the allocation.

A refused cache operation leaves descriptors and policy untouched.

## Table access preserves the monitor boundary

The OS accesses its EL1 root table, slot-1 level-2 table, and USB level-3 pages through an EL1-only, execute-never WB alias at `0x79e00000`, keeping the monitor's identity block invalid at EL1. The alias's immutable level-3 page is hashed in the cold Non-secure flush on every core before the OS edits page tables.

Lazy ledger startup (`apps/os/large.c`) reserves the application image area and bench volume first, then allocates 11 level-2 pages (45,056 bytes, one per upper gigabyte) from the top of the largest free WB extent so low aligned memory stays unfragmented. Upper slots split before any application address space exists. `app_space_build_tables()` preserves each block's cache attribute when copying level-2 tables and registers every private copy for future conversion. Wholly owned uniform WB gigabytes keep level-1 application blocks and stay allocated until OS stop (runtime splitting of an application level-1 block is unimplemented).

## USB DMA backing and slot admission

The OS reserves non-cacheable DMA memory below 4 GiB before enabling the
host. It admits only as many slots as the allocation backs. The default
limit of 127 comes from USB device addressing. A smaller build can set
`SUNSTONE_USB_HOST_DEVICES`.

[The layout](../../include/a733_usb_memory.h) separates controller data,
transfer pages and retained JPEG buffers. Only the transfer pages get a
read-only, non-executable EL0 alias. The OS reserves 12 MiB for them so
a webcam can assemble a frame while the application holds the preceding
one. Each isochronous payload occupies a 4 KiB page. Admission must also
leave room for the transfer ring. Older fixed-layout diagnostics reserve
4 MiB and cannot establish the OS limit.

A failed mapping retains the allocation and blocks retry. HID parser state
uses cached kernel memory sized for the admitted slots and HID instances.

## Validation and remaining qualification

- `checks/ledger-nc.py` exercises the real ledger hook and CPU adapter across all 32,768 maintenance operands per chunk, private copies, pinned extents, and negative controls omitting cache maintenance or TLB invalidation.
- `checks/usb-ledger-memory.py` and `checks/usb-hid-ledger.py` verify 24- and 127-device layouts, typed parent leases, cached HID allocation, and failure paths.
- `checks/usb-ledger-alias.py` and `checks/usb-memory-alias.py` verify cold table builds, payload-only EL0 permissions, break-before-make ordering, and early refusal before any table store or barrier.

Models verify instruction sequences and ownership only. Empty-port USB ledger startup, attached-device traffic, repeated lifecycle, and serial slot-depth declaration remain open on hardware.
