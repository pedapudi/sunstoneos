# A733 system IOMMU: fixed device mappings and cold installation

The native [table builder and controller](../drivers/iommu/a733_iommu.c) implement
page mappings, a polled initial configuration, and fault capture for the A733
system input/output memory management unit (IOMMU). The IOMMU translates device
addresses into physical RAM addresses and checks device read/write permissions.
This component has host and source-comparison evidence. It has no physical
qualification or native platform handoff.

The controller provides camera, decoder, encoder, display and G2D profiles. Each
installs fixed translations under a retained global lease. The component cannot
replace an enabled inherited directory, release that lease, remap live tables,
or reclaim buffers. Supervised profiles can retain all resources until planned
whole-board power removal; they do not require watchdog expiry or ROM return.
Returning operation requires separately qualified recovery.

The OS image uses a second component, the [IOMMU owner](../drivers/iommu/a733_iommu_owner.c), for every master that
it drives. The owner is described in
[The OS-image owner shares one directory among its masters](#the-os-image-owner-shares-one-directory-among-its-masters).

## Two banks serve ten physical masters

The register banks start at `0x03900000` and `0x03910000`, within a 128 KiB
register resource. Each bank has one directory base and a shared second-level
translation lookaside buffer (TLB), which caches address translations. Each
master has a separate first-level TLB and bypass control. Linux installs the
same directory into both banks; the native initial profile follows that model.
There are no per-master address spaces in this implementation.

| Global ID | Bank | Local ID | Master | Micro-TLB offset from `0x03900000` |
| --- | --- | --- | --- | --- |
| 0 | 0 | 0 | USB0/USB1 | `0x00400` |
| 1 | 0 | 1 | CSI camera input, including VIPP | `0x00600` |
| 2 | 0 | 2 | ISP | `0x00800` |
| 3 | 0 | 3 | Video encoder | `0x00a00` |
| 6 | 1 | 0 | Video decoder 0 | `0x10400` |
| 7 | 1 | 1 | Video decoder 1 | `0x10600` |
| 8 | 1 | 2 | Display engine 0 | `0x10800` |
| 9 | 1 | 3 | Deinterlacer | `0x10a00` |
| 10 | 1 | 4 | G2D | `0x10c00` |
| 11 | 1 | 5 | E-paper engine | `0x10e00` |

IDs 4 and 5 are absent and must not receive register accesses. The real-master
mask is `0x0fcf`. Global IDs use six slots per bank, including the two absent
slots. The device tree gives interrupt numbers SPI 170 and 171, version `0x16`,
prefetch value `0x3007f`, and range-invalidation mode 1 for both caches.
The effective vendor parser zero-initializes its platform data and never reads
the prefetch property. Its setup therefore writes zero to both prefetch controls.
The recorded ISP profile, which translates CSI master 1 and ISP master 2,
uses that effective zero value. Other profiles of drivers/iommu/a733_iommu.c
retain `0x3007f`; the OS-image owner's words are described below.

Each bank has its own prefetch control at offset `0x2c` (bank 1's at
`0x1002c`). Bits 0-6 enable prefetch for one master each, numbered by the
master's local ID in its bank; bits 16 and 17 are mode bits for the whole bank.
The vendor's older platform tables show the per-master bits: sun8iw20 uses
`0x30016` and sun8iw21 uses `0x30077`, and each clears exactly the bits of the
masters whose prefetch it disables, such as G2D. The vendor writes one value to
both banks; no vendor code writes them differently.
The source is `a733-iommu-v2-c` in [the source lock](../sources.lock.json),
functions `__init_plat_data_from_ofnode()` and `sunxi_iommu_hw_init()`.
The version value comes from source configuration, not a physical register read.

The A733 manual, printed page 406, confirms the two banks, their master groups,
16 GiB address spaces, independent bypass, and shared second-level TLBs.
It does not supply the IOMMU register or page-table descriptions. Its reference
to “MMU-600” does not establish an Arm SMMU programming interface; this driver
uses the board's Allwinner IOMMU v2 implementation.

The clock/reset controller has separate IOMMU0 and IOMMU1 gate/reset registers
at offsets `0x058c` and `0x05b4`. Each has system H/P/M clock gates and a system
reset. The device tree also assigns master power domains. Accessing another
master's micro registers requires its clocks and any applicable power domain to
be accessible. Camera-domain ownership alone cannot authorize accesses to the
USB, video, or display paths.

The controller's `accessible_masters` mask and the admission record's
`powered_masters` mask identify the authorized micro-register sets, not every
engine receiving power. The camera profile authorizes all ten sets; the decoder
uses `0x00c0`, encoder `0x0008`, display `0x0100`, and G2D `0x0400`.
The pinned device tree assigns DE0, the deinterlacer, G2D and e-paper to the same
display power domain.
Powering that domain does not authorize accesses to all four micro-register
sets. The USB master has no power-domain property in that device tree.

The GPU/display application can therefore use USB0 programmed I/O while retaining
the display mask `0x0100`. It does not enable USB DMA, install USB translations,
or inspect USB micro-register faults. Initial exclusion and drain still cover
every DMA master, and unexpected global bank faults retain the session.
The [G2D fill/copy application](history/g2d-20261213.md) uses the same exclusion rule with its
master-10 profile. Its fixed source, output and command mappings remain owned
until whole-board power removal.

## Page construction has explicit size and address limits

The [public interface](../include/a733_iommu.h) takes disjoint page-aligned
spans that specify device and physical addresses, lengths and device access
permissions. The caller keeps these declarations pinned and immutable until
the last table owner releases them.

The directory has 4096 32-bit entries and occupies 16 KiB. Each distinct
4 MiB device-address window touched by the mappings needs one 4 KiB leaf
table with 1024 entries. Standalone media applications count the windows
from the device addresses and lengths in their mapping declarations before
allocating the arena. They fill in physical addresses from the acquired extents
and submit the complete declarations to the builder. Camera capture and display
derive the count from their contiguous allocations. The caller aligns the arena
to 16 KiB in CPU and physical address space. The builder clears all unused
directory and leaf entries, including any extra slots in a reserved arena.
[Allwinner v2 table format](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/iommu/sunxi-iommu-pgtable.c)

A device address uses bits 33:22 for the directory index, bits 21:12 for the
second-level index, and bits 11:0 for the page offset. Directory entries contain
the table address and valid bit 0. Leaf entries contain the page address,
valid bit 1, read bit 2, and write bit 3. Both formats put physical address bits
33:32 into entry bits 9:8. Directory permissions are not populated: the pinned
allocator computes permission flags but does not install them in the entry.

The builder accepts device addresses from `0x1000` through `2^34 - 1` and CPU
physical addresses from `0x40000000` through `2^34 - 1`. Complete spans must fit
inside those bounds. Linux also describes a high-DRAM alias above 16 GiB; its
boundary conversion requires separate verification and is refused here.
The physical bound is `A733_IOMMU_PHYSICAL_LIMIT` in
[dma_address_width.h](../include/dma_address_width.h), because leaf and
directory bits 9:8 hold physical bits 33:32. The common initializer, which
every profile calls, further restricts device spans to end at or below
`A733_IOMMU_IOVA_LIMIT` (4 GiB). The limit matches the camera allocation mask
and applies to the decoder, encoder, ISP, G2D, deinterlace and display profiles
as well. [DMA address widths](dma-address-width.md) give the rule for every
DMA master.

The builder rejects incomplete pages, short or unaligned arenas, address
overflow, physical aliases and mappings over its own table storage.
It validates all inputs before modifying the arena or output binding.
Canonical validation compares every directory and leaf word with the admitted
spans, including unused entries. The platform must additionally reserve the
CPU aliases and prove that every physical span is authorized RAM.

For the native camera path, the video image postprocessor (VIPP) parameter
image has a read-only allocation including a guard. Each default 640 by 480
NV16 plane has 307200 payload bytes plus a mapped guard. Larger modes use the
[explicit native layout](designs/camera-native-modes.md). Parameter, Y, and UV mappings remain
separate. A device-specific tail or prefetch requirement must be established
before choosing additional mapped guard space. An unmapped adjacent page detects
an out-of-bounds access but does not prove that a device will avoid that access.

## Installation requires resolved global ownership

The platform admission callback acquires a stable nonzero token before its
first side effect. Pending admission and failures retain that token. Completed
admission must establish all of the following:

- Exclusive control of both IOMMU banks and all ten real masters.
- Exclusion of every master, with outstanding bus transactions and page-table
  walks independently drained.
- Resolved inherited firmware ownership, including table and buffer lifetimes.
- Accessible master power domains, retained clocks/resets, and IRQ ownership.
- Exclusive CPU/table/buffer reservations and an established CPU-to-physical
  alias for the table arena.
- Qualified recovery for returning operation, or an explicit plan to retain all
  resources until whole-board power removal for a supported supervised profile.

Native platform adapters carry these admission facts, but software checks do
not establish them on a physical board. Clearing an enable register or observing
an idle camera cannot establish them. The callback performs resource admission
and memory validation; native code constructs and installs the tables.

After admission, the controller refuses either enabled bank or existing bank,
directory-walk, leaf-walk, or master fault status. Thus even a completed admission cannot replace active
inherited mappings. It publishes the complete table arena to the point of
coherency before writing either directory base. The publication callback must
complete cache cleaning and its barrier before reporting success.

The controller writes both directory bases, prefetch controls and invalidation
modes. It disables IOMMU interrupts for polled operation, selects translation
for the selected profile, and selects bypass for other accessible masters.
It then follows the source's initial global flush, programs automatic clock gating, and enables
both banks. Ordinary configuration writes receive readback checks. Each poll
performs at most one platform or register operation and checks monotonic time
before and after it.

ACTIVE means this initial sequence completed. The higher-level global owner
may then admit the selected device's traffic while retaining every other
master's DMA exclusion.
The tables, clocks, domains and global token remain owned. Bypass does not
isolate another master from RAM; allowing a bypassed master to run requires
its own memory and resource policy.

## Cache invalidation does not establish safe reclamation

The source flush writes 3 to each bank's global flush request and 1 to each
accessible master's micro-TLB flush request. It waits 10 microseconds and clears
the global requests. It does not check a completion bit. The native controller
preserves this initial sequence and the minimum delay, with bounded polling.
It does not infer that the delay proves drain or permits memory reuse.

The source also has separate range invalidations for the TLB and page-table
walk cache. TLB range endpoints encode addresses shifted by 12; walk-cache
endpoints encode addresses shifted by 22. Each request uses the same fixed
delay followed by an explicit clear. These operations do not provide an
independent completion or reclamation contract, so the native controller does not
remap or unmap live tables. The OS-image owner does both, and requires its caller
to drain every master that used a span before unmapping it.

Page-table publication is distinct from payload cache maintenance. Camera
memory admission must prepare frame pages for device writes and the parameter
page for device reads. CPU access to captured data requires producer stop,
controller disable, independent bus drain, final error checks and cache
synchronization. The camera owns those operations. A capture-done bit cannot
release the IOMMU lease or table memory.

A system reset affects the bank and its shared translations. The source also
resets master bits at bank offset `0x10` during fault handling. Neither form of
reset proves that external bus transactions have retired. The native component
performs no reset, automatic recovery, or fault acknowledgment.

## Fault snapshots retain diagnostic and ownership state

Fault capture reads both bank status registers, both directory/leaf walk-status
registers, both walk error addresses and data words, and each accessible master's
status, address and data. Inaccessible micro-register sets are skipped; their
zero-filled slots are not observations. Array order follows the master table
above. High and low address words remain separate to preserve the raw evidence.

The source identifies bank status bits 16 and 17 as directory and leaf walk
faults; low bits identify local masters with permission faults. The native core
retains any nonzero bank, walk, or micro status as a fault, including statuses
whose interpretation needs more evidence. Captures are sequential samples,
not atomic snapshots. A failed read retains partial data with `complete` clear.

A fault retains the global token and all resources. Further diagnostic reads
are allowed while the admission proof remains valid; an empty later snapshot
cannot restore ACTIVE. The integration layer must continue holding power and
clock leases and must serialize every caller.

## The OS-image owner shares one directory among its masters

The owner holds the IOMMU for one OS-image lifetime. A device service attaches
its masters with their spans, maps and unmaps buffers while attached, and detaches
its masters in its quiesce step after draining them. Each span is a run of whole
pages with an IOVA below 4 GiB (`A733_IOMMU_IOVA_LIMIT`), a physical address in
DRAM below 2^34, and read, write or both permissions. The first caller
initializes the owner before publishing the mutex that serializes calls. The
allocator takes the first aligned gap between live reservations, including
unmapped guards. The last detach releases the page tables and preserves other
services' pending reservations. A service whose attach fails after taking
ownership keeps the backing pages and detaches its masters after the fault
drain.

- **First attach.** The owner takes the `A733_CLOCK_IOMMU_SYS` lease. It then
  records both banks' enable, interrupt status and walk status words, and the
  micro status and bypass words of the new masters and of USB master 0. A bank
  already enabled or any nonzero status word refuses the attach with no
  register write, and the lease is returned. Otherwise the owner allocates one
  16 KiB directory, writes the spans' entries, and programs both banks in the
  order of the Linux `sunxi_iommu_hw_init`: directory base, prefetch,
  range invalidation modes, interrupt enables (0), bypass (0 for the new
  masters, 1 for USB), a flush held for 10 microseconds, automatic clock
  gating, and enable. Every write except the flush requests is read back.
- **Prefetch.** The first attach writes bank 0's prefetch control `0x30079`,
  which is `0x3007f` with the CSI and ISP bits (1 and 2) clear, and bank 1's
  `0x3007f`, the value G2D (bank 1, local ID 4) passed its board runs with. It
  then reads bank 0's word again, so a board where the two offsets name one
  register fails the attach at that readback. No later attach writes either
  word, so G2D and the camera masters attach in either order. The CSI and ISP
  masters run without prefetch, as in the recorded ISP profile. That profile
  also had bank 0's mode bits clear, which only affect masters whose prefetch
  is enabled.
- **USB stays bypassed.** The device tree lists USB as an IOMMU master with no
  power domain, and the Linux setup writes its bypass to 1. The OS image's USB
  controllers run DMA throughout a session, so the first attach sets USB's
  bypass with the attached masters. The owner touches no other unattached
  master: those micro registers need the master's power domain and clocks, and
  the Linux register wrappers skip a master that has not probed.
- **Later attach and map.** The owner adds the new entries to the same
  directory. It allocates a 4 KiB second-level table the first time a span
  touches a 4 MiB window. It then invalidates the TLB from the span's first
  page to eight pages past its end, and the page-walk cache over the windows
  the span touches, in both banks, as `sunxi_zap_tlb` does for version 0x16.
  It then flushes the recipient masters' micro-TLBs while those masters are
  drained. An attach next sets the new masters' interrupt enable to 0 and bypass to 0,
  as `sunxi_enable_device_iommu` does. Neither writes a bank's directory base,
  enable or global flush, which other attached masters depend on. The new
  masters count as attached before their first micro write, so a failure
  among those writes still lets a detach return them to bypass.
- **Unmap.** The owner clears the entries, then invalidates the TLB and the
  page-walk cache over each span. Linux invalidates before clearing; clearing
  first prevents later walks from caching the old entries. The owner then
  flushes the drained masters' micro-TLBs before returning the addresses.
  The flush writes each master's request and waits 10 microseconds, as in
  `sunxi_tlb_flush` in `sunxi-iommu-v2.c:516–546`. The bank range registers
  have no documented guarantee of micro-TLB coverage. Decoder buffer growth
  retires the old mapping but keeps its guarded aperture. The owner can release
  the old backing pages after unmap and install a longer prefix at the same
  device address. Second-level tables stay allocated until the last detach.
- **Detach.** The owner reads each detached master's fault words into its
  fault record, then returns the master to bypass. If another master remains
  attached, the OS unmaps the detached masters' spans and releases their
  reservations. After the last master, the owner flushes every master whose micro
  registers it wrote in the lifetime, including masters detached earlier and
  USB, then disables both banks,
  releases every table and returns the clock lease. Linux has no disable path;
  its suspend only gates the clocks. If a bank does not read back disabled,
  the owner keeps the tables and the lease, because the bank may still walk them.
- **Faults.** Device interrupts stay disabled. A scan reads both banks for
  permission and page-walk faults and reads the requested master's micro
  status. The low bits in the bank words identify the sources within that
  bank. The owner records every identified master's status, error address and
  data before it clears shared status. Linux `sunxi-iommu-v2.c:1400–1407`
  names the clear sequence. The owner acknowledges each recorded walk level
  through `0x84`, clears asserted micro alarms through their `0x34`
  registers and pulses the corresponding master bits at bank offset `0x10`.
  A master's fault stays recorded until its next successful attach. A failed
  hardware update, an unowned fault source or a failed table allocation
  prevents further reservations and attaches. The owner retains the first
  failure's step, address and readback value. Faulted partial detach can leave
  reservations linked while peers hold the directory.

The owner is the only IOMMU programmer in an OS image. The OS build refuses
`SUNSTONE_A733_OS_USB_JPEG`, whose decoder still programs the banks through
drivers/iommu/a733_iommu.c, until that decoder attaches through the owner. The
two files also define one symbol, `a733_iommu_programmer`, so a link of both
fails.

Table memory comes from the caller through an allocation callback; the OS image
supplies non-cacheable pages from the unified allocator. The owner never writes
the IOMMU bus gate words. A caller attaches a master only while that master's
power domain is on and its clocks run.

Status: host-tested. The host test, [a733-iommu-owner.py](../checks/a733-iommu-owner.py),
runs one session in which G2D (master 10) attaches first and the decoder
(masters 6 and 7) attaches second; all three are on bank 1. A register model
records every access, and a walk model translates each master's IOVA from its
own bank's directory base through table memory. The test checks the
first-attach register sequence, that the second attach writes no directory base
or enable, that every page of both devices' spans walks to its physical page
with its permissions, refusals with no register access, fault recording, unmap,
a map across a 4 MiB boundary, the release of every table and the lease, and a
register that reads back a different value, which records the readback step,
offset and value and still detaches cleanly. It also checks that the last detach
flushes a master detached earlier, that a detach records the master's fault words
first, that a later attach failing among its micro writes leaves every master
detachable, that G2D and the camera masters attach in either order with the same
two prefetch words written once, that a model whose two prefetch offsets name one
register fails the first attach at bank 0's second readback, and that a link of the owner with drivers/iommu/a733_iommu.c
fails. A mutant that installs a second directory for the decoder's attach
fails because G2D's pages no longer walk from bank 1. The register and walk
model checks 1,000 G2D operations alternating between 64 MiB regions with
both decoder masters attached. Restoring bump allocation exhausts the space
on operation 60. The model also checks that retiring a decoder mapping keeps
its aperture available for a larger prefix and that the adjacent guards and
peer mapping remain intact. A mutant that omits the micro-TLB flush leaves the
old translation accessible.

The fault model checks concurrent faults in one bank, a walk fault in the
other bank and reattachment after detach. The [mutex check](../checks/os-iommu-mutex.py)
pauses initialization in the linked image and verifies that two concurrent
callers receive distinct device addresses. The G2D and video board records
cover the owner in their respective workloads. [IOMMU address reuse](evidence/iommu.jsonl),
[G2D board records](evidence/g2d.jsonl), [video board records](evidence/video.jsonl).

## Sources and focused evidence

All Linux anchors refer to revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` in
[the board kernel repository](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/iommu).
The source cache is `~/.cache/sunstoneos/sources/iommu/`.

| Source | Basis |
| --- | --- |
| `sunxi-iommu-v2.c:40–155, 460–546, 634–769` | Registers, two banks, master bypass/reset, initial flush, directory programming, range invalidation |
| `sunxi-iommu-v2.c:1246–1408` | Fault addresses, status meanings, source acknowledgment/reset behavior |
| `sunxi-iommu-pgtable.h:109–151` | 34-bit address geometry and high-DRAM alias conversion |
| `sunxi-iommu-pgtable.c:25–68, 114–173, 193–235` | Entry formats, directory allocation and leaf encoding |
| `arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi:418–518` | Master IDs, skip entries, clocks, resets, IRQs and invalidation configuration |
| A733 User Manual V1.00, printed pages 97–100, 406 | Clock/reset controls and IOMMU topology |

The manual pin is `a733-user-manual-1.00`, SHA-256
`cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`.
The reference check verifies its three Linux input hashes before compiling
isolated source functions. Pin proposals for central integration accompany the
external evidence; this component does not modify the central source lock.

No host check walks the native controller's published page tables or compares that controller with the Linux initialization, bypass, flush and leaf-encoding functions. The risks are incorrect permissions or addresses, publishing incomplete tables, overwriting inherited global state, and releasing resources after an unproven flush. Earlier host runs walked the published page tables, including a physical-address transition across 4 GiB, with adjacent unmapped pages, permissions, atomic refusal, all-master admission, cache publication, dropped writes, deadlines, time regression, partial admission and retained faults under AddressSanitizer and UndefinedBehaviorSanitizer. The core also compiled freestanding for AArch64. A compilation of unchanged Linux functions matched all 128 KiB of modeled registers except the explicit polled interrupt masks, and all 180 leaf entries across physical-address extensions and permissions.

Raw sources, executables, generated reference harnesses, logs and snapshots are
under `~/.cache/sunstoneos/evidence/iommu-20261016/`. The source comparison is in
`reference1`. Final host and AArch64 evidence is recorded in `snapshot2`.
The `walk-refusal/snapshot` evidence covers initial refusal for isolated
directory or leaf walk faults in either bank, before publication or register
writes. No physical accesses ran.

Integration must provide native memory/cache/MMIO operations and global
resource admission before connecting the camera. Qualification must then cover
translation faults, recovery, every other master, shared-bank concurrent traffic,
power transitions, buffer lifetime, and an independently established invalidation
completion contract. These remain hardware-support requirements.

Results of host checks that no longer exist are kept in the evidence record [iommu.jsonl](evidence/iommu.jsonl).
