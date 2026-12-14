# Native read-only microSD service

This is the record of the standalone SD read image (`sunstone-a733-storage-read`) as it stood when it was deleted on 2026-12-13 with the board session. The OS storage service (`apps/os/storage.c`) and its SD0 owner (`apps/os/sd_owner.c`, `apps/os/large_sd.c`) replace it; links to the deleted image files are plain text.

`sunstone-a733-storage-read.elf` identifies an inserted SD card on SD0 and
serves bounded reads from two fixed native client tasks. One MMC task owns
all controller and provider calls. A native application task reads its sealed
configured range twice, verifies the copied digest and acknowledges each
result. The USB task accepts host-selected ranges through the same native API.
The application runs under a supervised RAM-only lifetime with manual whole-board
power-removal recovery. It does not arm a watchdog or authorize media writes.

The service uses the existing MMC platform and controller, common clocks, PF
pins, rails, PMIC, register mutex and memory services. SD0 uses PF0–6 and
active-low detection on PF6. Profile zero retains the original one-bit mode:
its 800 kHz module clock produces a 400 kHz card clock. Profiles one and two
negotiate four-bit default speed and required high-speed operation at 3.3 V. Startup verifies the reset-held controller baseline,
then performs the existing local controller reset and card initialization. The service adds no post-fault reset, recovery pulses or retry. It exposes
no filesystem, raw command, write, erase, trim or update authority.

## Admission binds the entire lifetime

The 880-byte version-two session is hashed and privately sealed in EL3 before
provider construction. Its 592-byte board prefix selects workload 2: shared PMIC
and USB0 services. The storage suffix binds the MMC owner and authority, five
evidence hashes, exact inherited and desired pins, voltage mask, bounded
identification/read durations and the native application's sector range.
The complete session and immutable image geometry must match the tested image.

Physical admission requires current-instance evidence for these conditions:

- Exclusive SD0/card ownership, disabled and drained IRQ193, no outstanding DMA,
  command queue, encryption, remote client or other clock/reset writer. The initial
  authority selects either established cold state or one bounded CMD0 attempt.
- Private, permanently reserved, identity-mapped, inner-shareable controller
  memory. PIO profiles require cacheable RAM without aliases. DMA profiles also
  require exclusive cache-line ownership, no dirty aliases and private
  non-cacheable descriptors; page translations alone do not establish ownership.
- Qualified SD slot wiring, PF routing, pulls, drives, 3.3 V domain and detection.
- Qualified DCDC1/DC1SW2 3.3 V and CLDO5 1.8 V supply topology and settling.
- No card substitution during the admitted lifetime, one supervised attempt,
  full power-removal recovery and retention after uncertainty.

The PMIC service reads programmed supplies through its retained rail token.
These observations do not prove wiring, measured voltage or settling. The model
uses explicitly nonphysical records; it cannot authorize board execution.

The owner checks current provider reservations and the actual detect input
while idle and before reads. Detected removal permanently revokes both clients.
The existing card API copies cached CID/CSD/capacity after those checks; it does
not reread identity. An unobserved removal and replacement between observations
cannot establish that the original card remains inserted. Hotplug recovery and
card substitution remain unsupported modes.

## A sealed profile selects read-only SD bus negotiation

The existing 880-byte version-two session uses its former reserved word at
offset 860 as typed `sd_profile`. Zero selects the original one-bit 400 kHz
path. One selects four-bit default speed up to the card's CSD limit and
25 MHz. Two requires four-bit high speed at 50 MHz. Three requests UHS-I SDR104
at 1.8 V, with high speed as its fallback ([design](../sd-card.md)). Profile zero preserves its original
pin route and version-two response. Nonzero profiles also require a read-only,
file-backed SD capability marker in the actual image. An older legacy image
cannot be prepared for a new profile merely because its session size matches.
No CPU/startup geometry or code changes are part of this extension.

Wider profiles require complete PF0–5 data/command/clock routing and explicit
physical authority for that route, read-only card mode negotiation and stable
shared PERI0_400M ownership. The topology evidence binds the selected profile to
the exact image and board. All existing 3.3 V signaling, supply, detection,
exclusive ownership and recovery conditions remain required. Profiles one and
two admit no CMD11, voltage change, media write or uncertain-command fallback.
Profile three admits the single PF switch to 1.8 V and the CMD11 and CMD19
sequence; its preparation also requires topology authority for approved 1.8 V
signalling, an exclusive PF bank writer, observed adaptive withstand mode and
whole-board power removal after the lifetime.

The actual [MMC controller and platform](../sd-card.md) read SCR, negotiate ACMD6 and,
for profile two, check and select high speed through CMD6. Card-output disable
and completed update precede the local module-clock change. Completed timing
and clock readback plus final CMD13 precede client access. Native and USB clients
then use the existing copied read service without an additional command API.
The requested profile remains fixed for the session lifetime.

Nonzero profiles use response wire version four (version three before the UHS-I
profile) while retaining the 288-byte header and version-two read-request format. Bytes 280–283 contain requested
profile, actual bus width, card timing and module divisor in byte order.
Bytes 284–287 contain the derived integer card-clock rate. The observer checks
mode/card agreement, source/divider-derived rates and the CSD cap before accepting
completed reads. Pending or retained records may report incomplete mode state;
they carry no successful sector payload. A zero rate means unpublished state.
Module/card rates describe register configuration rather than measured frequency.
In version four the divisor byte's bit 7 selects the 300 MHz parent. Fact
words 6 and 7, write diagnostics that this read-only service never sets,
carry a completed read's elapsed microseconds and, for profile three, the UHS-I
outcome, capability bits, chosen sample delay and passing window. Negotiated
profiles poll an active read for up to 1 ms in one wake, so the elapsed time
runs from the first poll to completion without tick pacing; profile zero keeps
one poll per tick. The supervised launcher's `--throughput FIRST:SPAN` plan
reads 128 sequential and 96 pseudo-random 4 KiB requests and 32 single
sectors, and records MB/s and the per-block and per-request costs.

## First initialization can establish the card protocol state

A previously unexecuted read-only SD lifetime may select
`initialization_mode:"cmd0-once"` in its initial authority record. This policy
requires actual native SD 3.3 V signaling, no prior failed native SD lifetime,
exclusive ownership, and authorization for one bounded CMD0 initialization.
It requires the existing controller reset baseline checks; it does not assert
that the card is already cold. Both cold-state fields must be absent or false.
The default policy still requires both cold controller and cold card authority.
Maintenance and write admission are unchanged.

The [native platform](../../drivers/storage/a733_mmc_platform.c) checks that SDC0's
module clock is gated and its bus/reset bits are clear, and refuses enabled,
pending or active IRQ193 state. It checks the exact inherited PF pin configuration
and actual card presence. It enables the local bus while holding reset for at
least ten microseconds, then verifies reset release. An inherited enabled
controller or incompatible pin route remains a retained refusal; this policy
adds no takeover sequence.

The service also accepts the exact inherited PF mux word `0x0f3f3f33` for
PF0–6. The pinned A733 manual's `PF_CFG0` table and real-silicon kernel pinctrl
table decode PF0/1/3/5 function 3 as JTAG-MS/DO/DI/CK; PF2/4/6 are disabled.
This pattern requires `cmd0-once` initial authority with both
`rom_jtag_handoff_authorized:true` and `jtag_debug_clients_excluded:true`.
The pattern identifies the route; it cannot establish that debug clients are
absent. Other alternate-function patterns remain refused.

The shared banked pin manager compares every inherited mux, pull and drive
field before writes, reserves all seven pins, disables every mux, updates
pulls/drives and then enables the desired SD route with readback. The controller
remains gated and held in reset through pin handoff. An inherited-field mismatch
performs no pin writes; an uncertain write faults the pin manager and retains
ownership. The service does not restore JTAG or release pins after uncertainty.
Actual pulls, drives, supplies and signaling still need board-specific authority.

The [native controller](../../drivers/storage/sunxi_mmc.c) refuses an active command,
busy controller/card state or enabled DMA before its software reset. It waits
for reset bits to clear, configures one-bit legacy PIO and checks clock/control
readback. It then sends CMD0 once with zero argument and the initialization
sequence flag. Command completion alone cannot prove card reset because CMD0
has no response. The driver requires CMD8's voltage/check-pattern echo, bounded
CMD55/ACMD41 readiness, CID/RCA/CSD and selection, then CMD13 ready-for-data in
transfer state before exposing reads. Failure retains ownership without another
reset or CMD0 attempt.

The SD Association's [Physical Layer Simplified Specification version 7.10,
sections 4.2.1–4.2.2](https://www.sdcard.org/cms/wp-content/themes/sdcard-org/dl.php?f=Part1_Physical_Layer_Simplified_Specification_Ver7.10.pdf)
defines CMD0 as the SD-mode software reset except for cards in Inactive state.
It requires CMD8 before ACMD41 after reset. An Inactive card may therefore fail
this attempt and require subsequent external recovery. This policy does not
admit SPI mode, uncertain 1.8 V signaling, outstanding media writes or a failed
native session. Actual signaling authority remains necessary; the host GPIO
voltage setting alone cannot establish the card's signaling mode.

The pinned A733 manual's section 11.3.8.6 defines `SEND_INIT_SEQ` at command bit
15. The pinned bootloader's `drivers/mmc/sunxi_mmc.c` sets that flag for CMD0.
These are the existing [MMC source references](../sd-card.md), not runtime dependencies.
The first attempt preserves the medium: it issues initialization/identification
and read commands, with no media write, erase, trim or regulator change. A power
cycle is a recovery action after a retained failure, rather than a requirement
solely to assert cold card state before the first eligible attempt.

## An independent boot-CPU image retains the same service

`sunstone-a733-storage-read-single-core.elf` runs the same MMC owner, native
application client, USB client and shared providers on the boot CPU. Its
standalone CMake entry is `apps/storage-read-single-core`. It uses the physically
established AArch64 SRE FreeRTOS port, EL1 vectors, timer and MMU construction.
The application-specific EL3 entry configures only the boot CPU's GIC interface;
it launches no secondary CPU. Before GIC and provider setup, admission checks
all seven secondary CPUs against the existing OFF status/control/mode baseline.
EL1 preparation consumes its retained result. External authority must exclude every
other CPU power/reset writer for the complete admitted lifetime.

EL3 validates the existing contract and seals the complete session before
provider construction. The copied contract and both session snapshots occupy a
separate section that survives EL1 BSS clearing. Runtime preparation checks the
actual boot CPU, privilege, enabled caches/MMU, admitted startup deadline and
SD0 translation. Device mappings are outer-shareable; the private PIO buffer
remains cacheable and inner-shareable. The diagnostic log shares the correctly
aligned non-cacheable result block.

The existing USB0 handoff word may select mode 2 only for this image profile.
Its reviewed USB ownership evidence must authorize one ROM device takeover,
exclude other clients and DMA writers, and establish that ROM used PIO with no
undrained DMA. The driver checks the exact inherited device-only state and
inactive DMA channels before disconnect stabilization and its bounded local
reset. Elapsed stabilization time does not establish DMA completion. USB1 and
the shared 24 MHz reference remain reserved and unchanged.

The secure timer expires at the existing admitted session deadline. Expiry,
exceptions and fatal exits halt with all controller, provider, buffer and lock
ownership retained. They perform no reset or resource release. Recovery requires
whole-board power removal, including all attached power sources. This startup
policy needs coordinator review and physical qualification on the selected
board before execution.

The image has its own immutable startup marker and manifest profile,
`storage-read-single-core-supervised-v2`. The common preparer verifies the actual
ELF entry, read-only marker and service geometry. The existing host still requires
both native reads and every requested USB range. This image supports independent
peripheral qualification; all-core FreeRTOS support remains required.

One native link and focused software checks pass for this profile: twelve
startup/admission cases, native two-client repeated reads, USB fragmentation and
acknowledgement, and common host acceptance of two ranges plus both native reads.
The compiled closure contains 161 objects and 407 inputs. Evidence is under
`~/.cache/sunstoneos/evidence/sd-single-core-20261018/`; the ELF SHA-256 is
`3e43f74e28881003e979fc900d6c7d0bd613e4001ce2d64100d2890ca6367344`.
The checks model GIC registers, cache publication, the hardware translation walk,
card/MMIO effects, scheduling and USB completion. They execute table construction,
sealed-session consumers and static task/provider construction, stopping before
scheduler entry in the startup check. Physical startup, ROM takeover and SD/USB
operation on the selected board remain unqualified.

## Two copied client slots share one controller buffer

Image startup binds the actual USB task and native application task to two
fixed slots. The public API is `apps/storage-read/storage_read_service.h`.
Each client may retain one copied request or unread result. A request contains
a first sector, a bounded count of 512-byte blocks and a monotonically
increasing client request ID. SD profiles 2 and 3 accept up to 64 blocks through
DMA. Profiles 0 and 1 and the separate eMMC image retain eight-block PIO. The service assigns a distinct increasing ticket. Slot
ownership also binds the admitted epoch and generation.

Submission checks the complete range using subtraction from decoded capacity.
It checks sector or byte command addressing and rejects overflow before any
provider read call. Descriptors and output spans must exclude private service,
provider and immutable session storage. Client pointers are never retained.
Only the MMC owner advances platform/controller state. It selects the oldest
queued ticket and reads through one fixed controller buffer. The SD image
reserves 32768 bytes; the eMMC image retains 4096 bytes.

A complete read requires controller integrity, data completion and automatic
CMD12 completion for a multi-block transfer. PIO also checks the idle FIFO and
final CMD13 card status. DMA instead verifies IDMAC status, the exact descriptor
chain and cleared OWN bits, then completes bounded controller/IDMAC drain and
the AFTER cache operation before DONE. Only successful actual `take` returns
the core to READY and releases its borrowed buffer. A separate owner
step copies the verified bytes and digest into the selected client's result
slot before another request can reuse controller memory. The other client's
payload, digest, request identity and completion remain immutable while the
controller serves a different range. Wire records also include live controller
diagnostics, which may change between copies.

A client acknowledges its exact successful ticket only after consuming its
copy. The native application verifies the copied digest and acknowledges it.
USB acknowledges only after TX callbacks account for every queued result byte.
Only the slot owner can acknowledge or target its ticket for cancellation.
No dynamic registration or general storage framework is involved.

## Private DMA buffers for high-speed reads

The SD constructor selects DMA only for profiles 2 and 3. Its descriptor pointer
comes from the linked non-cacheable pool at `0x41c00000`; neither the session nor
a client supplies it. The existing 2 MiB pool remains reserved, and the fixed
33-descriptor allocation occupies 528 bytes. Public request, result and output
pointers must exclude the whole reservation. Admission checks every descriptor
page as writable identity-mapped Normal NC (`0x44`) and every controller-buffer
page as writable identity-mapped Normal WB (`0xff`), both inner-shareable.

The controller buffer begins and ends on 64-byte boundaries, separate from
service state and copied replies. The cache callback accepts only the actual
native cookie, exact private descriptor configuration, exact buffer and a
whole-sector span within that allocation. It cleans before device ownership and
invalidates only through the existing MMC AFTER phase. The core verifies the
chain, completion and bounded reset/idle drain before AFTER and DONE; actual
`take` precedes publication into a client slot. Failed cache maintenance, loss,
cancellation or deadline retains the lifetime and its storage.

The preparer binds the actual ELF's immutable payload geometry and DMA marker,
including the profile mask, maximum blocks and descriptor extent. DMA profiles
require image-bound `private_dma_buffer`, `private_uncached_descriptors`,
`exclusive_cache_line_ownership` and `no_dirty_aliases` evidence. Legacy PIO and
eMMC keep their existing memory facts and request limits. Profile 3 retains its
separate 1.8 V authority even when the card declines S18A and falls back to
high-speed operation; this consumer adds no CMD11 or tuning sequence.

Five existing SD buffers grow by 28 KiB each: the controller buffer, two copied
slots, the native client's reply and USB's reply. This adds 140 KiB plus alignment
padding, with no new task, request buffer, FIFO or memory reservation. One
64-sector read uses eight data descriptors and a zero sentinel. It removes
8192 CPU FIFO word reads for that payload, while retaining the existing copy,
digest and two cache operations. The core's maximum remains 256 sectors; this
consumer chooses 64 to bound its five permanent allocations.

The actual single-core build adds 143360 bytes of live BSS and 744 bytes of
function code against the preserved PIO build. The linked text extent stays
536624 bytes because the fixed layout already contained padding. The separately
merged PMIC changes add another 48 function bytes. The same 32 KiB card model
uses one CMD18, zero CPU payload FIFO reads and five worker ticks with DMA,
compared with eight CMD18s, 8192 FIFO word reads and 40 ticks with PIO. These are
operation counts, not measured physical throughput. Focused linked checks also
cover both clients, final-IN ACK, native consumption, mapping/cache/ownership
failure, unchanged PIO limits and the profile-3 no-S18A fallback. The host
captures complete native-produced records through fragmented transport and
checks the actual ELF and memory authority. Evidence is preserved under
`~/.cache/sunstoneos/evidence/resume-storage-read-dma-1026/`. Physical DMA
coherence and throughput remain unqualified for this supervised image.

## Deadlines and uncertainty retain ownership

Each request deadline begins at submission and includes queue time, controller
work and unread completed output. Expiry of any queued, active or completed
request permanently revokes the entire service lifetime. Cancellation of a
matching queued or active/completed ticket also revokes both clients. This
conservative policy preserves another client's active borrower when one queued
request is canceled. A clean acknowledgement permits another request; a fault,
removal, cancellation or deadline never permits post-fault buffer reuse.

The owner retries only explicit BUSY metadata serialization or manager
bookkeeping. It does not retry card operations. Platform retention makes no
controller reset, release or recovery call. An uncertain MMIO access can retain
the common register mutex and stop USB as well as storage. Owned RAM retains
diagnostics, but an error transfer is not guaranteed. Deadlines cannot recover
a stalled MMIO instruction. Every supply must be removed before resource reuse.

## USB records preserve request and transfer identity

Host commands form a bounded byte stream. Byte zero requests a copied status
or result. Byte one irrevocably cancels the entire session. A read command is
32 little-endian bytes: opcode 2, version 2, size 32, block count, request ID,
first sector and zero reserved field. Opcode 3 uses the same geometry with a
ticket at offset 8 and the other argument fields zero to cancel that ticket.
The adapter assembles fragmented commands without borrowing endpoint buffers.
The host permits one command/response transaction at a time.

The 288-byte version-two header contains status, epoch, generation, sector
digest, cached card identity/capacity, controller facts, build ID, ticket, first
sector, request ID, block count and client slot. It also reports the native
application's result and completed read count. Status values are pending 0,
success 1, retained lifetime 2, idle client 3 and rejected request 4. Only success
appends the requested sector bytes: up to 32768 for SD profiles 2/3, or 4096
for PIO profiles. The largest complete record is 33056 bytes, including its
288-byte header; USB adds no application framing. The observer checks the exact
request/client/ticket/range and digest; it makes no filesystem-validity claim.

USB uses its own copied staging buffer. Submission of bytes does not prove
transfer completion. A partially queued frame keeps its buffer and byte counters
until actual completion callbacks account for accepted bytes. Revocation abandons
unsent bytes. Disconnect or suspend permanently revokes the lifetime and retains
staging state; remount cannot revive it. Already accepted bytes cannot be
retracted. A canceling host must reject that lifetime and discard partial frames.

## Build and validation

Enable `SUNSTONE_A733_STORAGE_READ` and build `sunstone-a733-storage-read` with
the pinned board dependencies. The target inherits supervised boot and shared
providers and includes the actual MMC platform/native/core. Use the accepted
Make generator and toolchain. Freeze the final image and complete compiler
closure before executing focused checks.

`apps/storage-read/prepare.py` seals a new session, range, epoch and generation
from the actual tested image and reviewed authority. The host adapter,
`tools/check-a733-storage-read-supervised.py`, captures one to four requested
ranges; its default plan reads sectors zero and one. `--read FIRST:BLOCKS` selects
each range. It preserves fragments and complete records before further I/O and
rejects stale or mismatched results. Queue, board identity, lock and manual
recovery requirements remain in the existing supervised tooling.

The affected native image and eleven new composition cases pass. Host checks
also pass for repeated range capture, fragmented durable records, stale-result
refusal and the version-two producer/package. The compiled closure contains
166 objects and 589 inputs. Evidence is under
`~/.cache/sunstoneos/evidence/storage-read-service-20261018/`.
The checks execute actual linked application and MMC code; scheduling, shared
provider returns, card/MMIO and USB completion are modeled. Physical card reads and negotiated bus/timing operation,
UHS/voltage switching/tuning, filesystem operations, updates and watchdog recovery
remain unqualified. Neither current board has populated eMMC or UFS; those media
are not physical qualification targets for these boards.
The coordinator alone may prepare and execute a reviewed physical request after
recovery of the quarantined board instance and establishment of current authority.

Host success requires both USB range completion and the native application's
successful completion of two reads. After the USB ranges finish, bounded status
queries wait for that native result within the existing capture deadline.
A native failure stops further requests; an incomplete count cannot establish
success. This host check reuses the preserved image and launcher.

The exact ROM pin handoff passes focused actual-provider composition checks for
identification/read, inherited mismatch, active module clock, uncertain pin write
and unsupported nearby mux. Five host authority cases and the actual native
session/configuration parser also pass. MMIO, card and time effects remain
modeled. The subsequent adaptive-voltage image recompiles only SD platform and its
unique build identity; it reuses all 164 other pin-handoff objects, including
SD admission and native startup. Its ELF hash is
`f9a8d5da96c08fb5d8111c3fd9cc81389a15ca9080255b21184c15d076e9cc95`.
Evidence is under `~/.cache/sunstoneos/evidence/second-board-20261018-3-3/sd-rom-pins/`.
This image retains the earlier storage startup profile; newer CPU/startup
corrections are not included. Physical entry still requires the coordinator's
admission of that exact profile.

PF adaptive mode is accepted only with sensed 3.3 V, selected 3.3 V and the
original mode unchanged throughout live checks. Four focused actual-provider
cases pass for an adaptive-mode read and separate mode, status and selector
loss during a pending read. Each loss retains ownership and the buffer before
further card commands. This adds no voltage writes or switching commands.
Qualified stable supplies, actual signaling and excluded voltage writers remain
required. Adaptive evidence is under
`~/.cache/sunstoneos/evidence/second-board-20261018-3-3/sd-adaptive-voltage/`.

## Negotiated SD mode software evidence

Evidence is under `~/.cache/sunstoneos/evidence/sd-bus-modes-20261019/`.
The final single-core native ELF SHA-256 is
`0ff1d98d381f5435b83cb84e876e922d88f1666fa44295ec74f37f112c53adb1`.
Selected sanitizer checks execute actual SCR/ACMD6/CMD6 and read state machines,
CSD-capped 25 MHz, 20 MHz and 14,285,714 Hz plans, required 50 MHz high speed,
exact transfer sizes and retained mode/clock/time/owner failures. Actual provider
composition checks full PF ownership, independent 400 MHz parent proof, gated
module changes and copied card/block completion.

The linked native service/native filter/core executes both negotiated profiles
with modeled providers, card/MMIO, time and scheduling. Each profile completes
two native application reads and two copied host ranges. Production preparation,
explicit wire-version/CSD/mode refusal and fragmented durable host capture pass.
Six authority refusals were separately checked at the new exact predicate after
a fixture correction; successful nominal results were preserved.

An immutable capability object prevents preparation of new profiles against the
accepted older legacy image. The final diagnostic fix selects the wire version
from the admitted session before owner construction. Linked checks cover pending
and early mapping-failure diagnostics for each profile. Of 162 linked objects,
160 remain identical to the preceding marker image; only native service and
build identity objects change. Within the native object, only
`storage_read_copy` changes. The comparison and source closure are preserved in
`early-copy-object-comparison.json`, `compiled-dependencies-complete.json` and
`image-complete/image-input-manifest.json`.

Final preparation and observation binding appear in `complete-binding/result.json`.
Derived observations replace only session identity and image build identity;
card, mode and data facts retain their accepted bytes. The retained runtime
functions support reuse of completed read checks. Prior identification, original
profile, client retention and startup evidence retains its original scope.

Focused Astra review found no actionable core/protocol/platform/filter risk.
Its diagnostic wire-version finding is closed by the focused linked checks.
These software checks do not qualify actual card signaling, timing margins,
clock frequency, removal, recovery or concurrent physical workloads. No device,
USB or queue access occurred. Both fitted microSD cards still require supervised,
read-only qualification; absent eMMC and UFS are not targets. Where supported,
UHS/voltage switching, tuning, interrupts, DMA, writes, recovery and power
management remain outstanding functional requirements. No benchmark is claimed.


## Current shared USB layout composition

The SD image rebuilt from integration revision `45fa0fe` includes the current
USB HID types and class unit. Its ELF SHA-256 is
`141078f41ea22546a55117dd21245655a20162d4d09487a6647bad7ddf0a9d78`.
Evidence is under `~/.cache/sunstoneos/evidence/sd-shared-usb-20261019/`.
All 163 linked objects and 411 compiled dependencies are frozen together;
the earlier six-input USB difference is absent from this image.

The embedded host grows the board application by 448 bytes. The selected linked
case covers task/client bindings, two native-client reads, and one USB0 copied
read through fragmented request assembly, TX completion and acknowledgment.
Separate actual `board_live()` cases check the moved fatal and lifetime fields
for healthy, fatal and expired states. Production preparation, observer identity
refusals and image linker bounds pass. Shared provider returns, card/MMIO, time
and scheduling remain modeled. No USB HID execution or CPU/startup qualification
is claimed; the conditional NPU hooks are inactive in this target.

Allocated object sections and symbolic relocations are compared with the
preceding image in `object-comparison.json`. MMC protocol and platform code
retain their accepted content, so mode, clock and refusal evidence is reused.
Focused Astra review closes the liveness-layout coverage finding. The earlier
frozen image remains preserved. Both microSD cards still require supervised
physical qualification; this rebuild adds no device access or card writes.
