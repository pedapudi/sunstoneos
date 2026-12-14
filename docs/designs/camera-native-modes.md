# Native OV5640 image sizes and bounded memory

Status: implemented and host-tested. The consumer is the native still and
finite-stream camera application, on either camera connector. No camera is
attached; source and model checks cannot qualify physical images, receiver
timing, DRAM ownership, or recovery.

## One sensor mode per image

`drivers/camera/ov5640.c` derives ten UYVY modes, from 160 by 120 through 2592
by 1944. A build selection (`SUNSTONE_CAMERA_SIZE`, default VGA) picks one size.
The sensor mode is `ov5640_mode_get(size, OV5640_UYVY, 0)` with the source's
default frame length. Native admission compares its derived dimensions with the
selected allocation geometry before allocating or accessing hardware, and
receiver admission compares the complete selected mode, including link and
pixel rates. No runtime mode switch is admitted after construction.

An immutable, file-backed ELF profile records the selected size, width, height,
UYVY input and NV16 output, still or stream operation, plane and slot lengths,
table capacity, and linked memory reservation. The build identity includes these
values and every defining source. Host preparation reads the profile from a
read-only load segment, validates its arithmetic and the linker symbols;
host observation uses the profile. The USB wire layout carries no additional fields: the image identity
authenticates the profile, and each USB response carries the total payload
length. Preserved VGA images form an explicit legacy profile.

## Guarded planes and retained output

For width W and height H, payload P = W * H, page-rounded payload
Q = ceil(P / 4096) * 4096, and slot S = Q + 4096. Each slot holds P image bytes,
page-rounding padding, and one 4096-byte guard. Copy and USB lengths use P,
never Q or S, which handles sizes whose payload is not a multiple of a page.

The source allocation contains the IOMMU tables, 8192 parameter bytes, and two
guarded slots for still capture or six for the three-slot stream. The parameter
allocation includes its 4096-byte guard. Still capture uses a separate CPU-owned
allocation, rounded to complete pages, for 2 × P output bytes. Stream output
stays in the retired slot. The arena contains a 16 KiB root and a 4 KiB leaf
for each 4 MiB window covered by the parameters and source slots.

| Size | Plane payload | Slot including padding and guard | Still total | Stream total |
| --- | ---: | ---: | ---: | ---: |
| 160 by 120 | 19,200 | 24,576 | 118,784 | 176,128 |
| 176 by 144 | 25,344 | 32,768 | 147,456 | 225,280 |
| 320 by 240 | 76,800 | 81,920 | 348,160 | 520,192 |
| 640 by 480 | 307,200 | 311,296 | 1,265,664 | 1,896,448 |
| 720 by 480 | 345,600 | 352,256 | 1,425,408 | 2,142,208 |
| 720 by 576 | 414,720 | 421,888 | 1,703,936 | 2,560,000 |
| 1024 by 768 | 786,432 | 790,528 | 3,182,592 | 4,775,936 |
| 1280 by 720 | 921,600 | 925,696 | 3,723,264 | 5,586,944 |
| 1920 by 1080 | 2,073,600 | 2,080,768 | 8,339,456 | 12,521,472 |
| 2592 by 1944 | 5,038,848 | 5,046,272 | 20,209,664 | 30,334,976 |

Totals include tables, parameters and source slots. Still totals also include
the page-rounded output allocation. The source allocation's 16 KiB alignment
can consume up to 12,288 bytes in the compact pool. The maximum profile's
fixed pool address is already aligned.

Images whose operation fits use the 2 MiB compact pool. Larger images use a
camera-only 32 MiB write-back pool at the half-open physical and identity CPU
range `0x48000000..0x4a000000` (`A733_CAMERA_POOL_START` and `_END` in
`include/a733_camera_profile.h`). Its allocator keeps page alignment, with
16 KiB requested for the source allocation, and uses the bounded ledger without
the general extended pool's coarse allocation class.

The largest stream has this layout:

| Object | Physical and CPU range | Bytes |
| --- | --- | ---: |
| Directory and eight leaf tables | `0x48000000..0x4800c000` | 49,152 |
| Parameters and guard | `0x4800c000..0x4800e000` | 8,192 |
| Y slot 0 | `0x4800e000..0x484de000` | 5,046,272 |
| Y slot 1 | `0x484de000..0x489ae000` | 5,046,272 |
| Y slot 2 | `0x489ae000..0x48e7e000` | 5,046,272 |
| UV slot 0 | `0x48e7e000..0x4934e000` | 5,046,272 |
| UV slot 1 | `0x4934e000..0x4981e000` | 5,046,272 |
| UV slot 2 | `0x4981e000..0x49cee000` | 5,046,272 |
| Unallocated remainder | `0x49cee000..0x4a000000` | 3,219,456 |

The source allocation is 30,334,976 bytes. The exported frame contains
10,077,696 image bytes. Each source plane slot has 3328 padding bytes followed
by the 4096-byte guard. The device's access beyond the image payload remains
a physical qualification condition.

Device addresses start at `0x10000000` for parameters. Y starts at
`0x10002000` and UV follows all three Y slots. The final mapped byte is below
`0x11ce2000`, within eight 4 MiB windows. The parameter span is read-only to
the device and the plane spans are write-only. CPU aliases resolve to the
allocated physical spans with write-back attributes.

## IOMMU capacity

The camera mode starts on a 4 MiB IOVA boundary. Its table size is the
16 KiB root plus 4 KiB for each window covered by the contiguous parameter
and plane spans. Capture passes that reservation to `a733_iommu_build`.
The builder checks addresses, span aliases and arena capacity before modifying
the output or table memory. Validation checks every directory and leaf entry
against the admitted spans. The native publication callback uses the admitted
address and length.

The reference is the Allwinner IOMMU v2 page-table implementation at Linux
revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`: 34-bit IOVAs, a 22-bit
directory shift, and 12-bit pages. The source and header SHA-256 values are
`c48d2f4c80f3d15455e811eaddbea0ab485af217654f9823e927fe299f329b76` and
`93ff578b4632306c9403f1edd9c5e1841558d465ecc112caf07346d47373eba3`; both cached
files match `sources.lock.json`. Larger tables extend software storage only;
the hardware page format and device page size are unchanged.

## Pool binding before CPU mappings

This section describes the standalone camera application, deleted on 2026-12-13 with its
session ([camera application](../history/camera-application-20261213.md)). The driver's size
rules above remain.

The camera linker patch reserves the external pool as a distinct NOLOAD
segment. Code, mutable application state, the session at `0x41f00000` (of that image), and the
monitor and CPU tables at `0x42000000..0x42200000` keep separate reservations.
The external segment is writable, non-executable, identity-addressed, and has
zero file bytes. The host uploaded only initialized image segments and the
session; it neither uploaded nor cleared the 32 MiB reservation.

The camera boot hook retained and validated the session before CPU table
construction. A camera-only mapping admission hook required that retained
session, the compiled image and profile identity, the exact linker pool
endpoints, and no non-cacheable pool, and it succeeded before any external
mapping was added. The host required DDR ownership evidence for both
`0x41000000..0x42200000` and `0x48000000..0x4a000000`, bound to the image and
session memory digest. A compact reservation record cannot admit a large image.

Sixteen 2 MiB blocks are added in both EL3 and EL1, inner-shareable write-back
with matching physical addresses. EL3 uses the non-secure descriptor bits; EL1
denies EL0 access; both deny execution. The camera application rejects general
extended, NPU large-graph, and GPU read-only-pool build combinations, and its
external branch excludes the broad DRAM decode and mapping pass even when that
provider would return success. The compact and general extended branches keep
their own admission and maps.

Pre-scheduler pool preparation checks one write translation per 2 MiB block
and publishes the allocator only after every check succeeds; the camera check
requires the exact endpoints. There is no fallback to a smaller reservation or
to the general 768 MiB pool, and failed admission publishes no allocator. The
one-second boot deadline and sixty-second supervised session bounded the run; no
physical startup time follows from the memory estimate.

## Bounded delivery and retained stop

Still capture copies each payload into an owned output allocation. Finite
streaming requests sensor stop while exporting one completed slot that no DMA
address register can name. Resources and mappings stay allocated through
stop and fault.

USB reads the completed immutable frame. The largest frame takes 2,461
requests of at most 4,096 bytes, ending with a 1,536-byte response payload.
The host derives the payload request count from the validated geometry and
bounds all transfers by one absolute deadline. Responses include the wire
version's 72- or 80-byte header.

The packet-drain provider refuses after the sensor stop attempt. The stream
reports retained status and forbids reuse before whole-board power removal.

Receiver settle and deskew are explicit per-port admission inputs. A larger mode
has its source-derived lane rate and needs matching physical timing evidence,
which neither the cached reference nor modeled images provide.

## Work and validation

A still capture makes two allocations and copies the completed image. The
stream allocates its source once and USB copies requested bytes from the
retired slot. Admission fills the guarded source area. At completion the
consumer invalidates only the delivered payloads. The largest stream scans
12,288 words in its IOMMU table arena. Physical cache-operation time and the
maximum interval between DMA status samples need board measurement.

The [layout check](../../checks/a733-camera-native.py) verifies the mode and
IOMMU layout for all ten sizes. The [composition model](../../checks/a733-camera-stream.py)
checks frame ownership and loss accounting. The application check
covers the stream's interrupt handoff, stop retention and USB response bytes.
Historical layout and host packaging records are in
[camera-native-modes.jsonl](../evidence/camera-native-modes.jsonl).

## Shared scope and limitations

Shared files: `include/a733_iommu.h`, `drivers/iommu/a733_iommu.c`,
`include/a733_device_memory_layout.h`, `platform/a733-smp-cached/memory.c` and
`platform/a733/memory_reservations.c`. No shared scheduler, USB wire, or
recovery-policy change is needed. The camera samples its three configured rails
through the PMIC provider and borrows their shared parent lease; it does not
initialize the GPU consumer or request exclusive DCDC4 control.

- No board run exercises any size; physical images, receiver timing, DMA
  status gap, drain and startup time are unqualified.
