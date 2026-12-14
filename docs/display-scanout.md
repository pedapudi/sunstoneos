# Native display scanout coordination

The scanout coordinator runs the existing A733 PHY, DSI video, LCD1, and display
engine controllers as one lifecycle. It admits one immutable XRGB8888 framebuffer
for the implemented UCH3 → DE1 → LCD1 → DSI1 path. Its orchestration is
implemented; no host check remains. Physical scanout remains unqualified.

The interface is `include/display_scanout.h`; the implementation is
`drivers/display/display_scanout.c`. One privileged FreeRTOS owner supplies
the platform provider, a board identity, a selected panel identity, timing,
and a framebuffer descriptor. The coordinator allocates no memory and creates
no task. The caller schedules bounded polling and explicit observation.

## Resource and framebuffer tokens bind the complete request

The provider returns two persistent tokens from its real ownership registries.
Nonzero identifiers supplied by a caller cannot establish ownership. The
provider authenticates each token against its registry, generations, physical
configuration, and the complete request.

The resource token records owner, board, panel, token generation, recovery
generation, and exact reference, host, HS, and LS clock rates. Its scopes cover:

- The entire display engine, both outputs, all channels, shared selectors,
  line-buffer partition, urgency, offline/writeback controls, and register queues.
- The complete VO0 shared selector words at offsets `0x04`, `0x0c`, and `0x20`,
  excluding every LCD, LVDS, and DSI writer that can affect them.
- LCD1 and the DSI1/COMBOPHY1/display-PLL1 group, including the selected host/PHY
  shared reset and stable clock parents.
- The selected panel's pins, power, reset, and command-controller ownership.
- The memory route, address translation/IOMMU policy, fabric clocks, and
  independently qualified recovery mechanism.

DSI1 uses CCU clock/reset words `0x1588` and `0x158c`. The corresponding DSI0
words are `0x1580` and `0x1584`. Host/PHY shared-reset exclusion applies to the
selected instance. It does not imply that both DSI instances use one reset word.

The framebuffer token records owner, frame identity, CPU address, device
address, mapped span, pitch, allocation generation, mapping generation, cache
visibility generation, and immutable device-read state. The provider must
authenticate allocator ownership, translation, aliases, cache-line isolation,
fetch-burst padding, and completed cache publication. Those obligations also
exclude overlap with coordinator, callback, or other live CPU storage.

The coordinator requires the returned extents to equal the requested extents.
It checks CPU address alignment and range, then uses the existing
[DE planner](display-engine.md) to validate the device range, pitch, padded
image span, and exact display timing. It never derives a device address from
a CPU pointer. The provider pins the mapping and cache state for the complete
token lifetime, including faults.

Acquisition may complete, remain pending, or fail. Before a reservation or
physical effect, the provider publishes the complete token. A pending call
with a zero token has no effects. Once published, a token remains immutable
and does not expire. If a later acquisition returns a changed token, the
coordinator retains both the original identity and the unexpected output for
recovery. It does not silently replace the reservation.

## Preparation establishes the inactive pipeline

`display_scanout_init()` copies the request and provider and validates geometry
without callbacks. `display_scanout_prepare()` starts one operation with an
absolute deadline covering every preparation step:

1. Acquire the combined resources and immutable framebuffer mapping.
2. Run the actual [PHY controller](dsi-phy.md) against an authenticated inherited,
   enabled, locked PLL with the requested factors.
3. Prepare the selected panel through its bounded command-controller callback.
4. Run the actual [DSI video preparation](dsi-video.md) while the pixel producer
   remains inactive.
5. Prepare [LCD1](tcon-lcd.md), then prepare the [DE framebuffer](display-engine.md).

Resource acquisition must establish the COMBOPHY1 display-PLL clock selector
while the PHY is inactive, before PHY preparation. The coordinator cannot
substitute PLL lock observations for a verified cold-start sequence.

The panel callback owns the DSI1 command engine under the same resource lease.
It must call the real command controller for the selected panel's LP commands
and implement the panel's power, reset, and timing requirements. Completion
requires an idle command engine and panel readiness for video. PHY readiness
alone cannot satisfy that contract. No unspecified panel or generic display-on
sequence is assumed.

Every leaf controller receives admission adapters from the coordinator. These
adapters check the actual predecessor controller states and then authenticate
the resource and framebuffer tokens through the platform provider. Caller
booleans cannot substitute for those controller states or registry checks.
Successful preparation reaches `READY` with the producer inactive.

## Start and observation use the live controller states

`START` arms the DE, starts LCD1, and then starts the DSI video engine. LCD1
admission requires DE armed and DSI prepared. DSI admission requires DE armed,
LCD1 active, completed panel preparation, and the same live resource token.

`ACTIVE` records successful composed controller startup. It does not prove
panel reception, correct electrical signaling, or visible pixels. The owner
must explicitly request `OBSERVE` to run the DE, LCD1, and DSI observation paths.
Observation preserves ownership and does not acknowledge hardware flags.

Each leaf retains its existing deadline, readback, and fault behavior. The
coordinator performs one provider or leaf step per poll, with additional time
callbacks. It uses one monotonic clock and one deadline for the complete
requested operation. Pending panel and completion callbacks are reauthenticated
before their next step. The owner and provider must remain serialized and
non-reentrant.

## Stop requires independent transaction and output completion

`STOP` follows this order:

1. Stop the DSI instruction engine while DE and LCD1 continue providing pixels.
2. Disable the DE producer while LCD1 and the required clocks remain available.
3. Wait for independent evidence that DE memory transactions have drained.
4. Stop LCD1 after the platform provider authenticates that drain proof.
5. Wait for independent external-output and panel quiescence evidence.

The drain proof must cover fetches, prefetch, writeback, offline composition,
and register queues, with new transactions excluded. A cleared enable bit or
frame-end observation cannot establish these conditions. The output proof must
cover the external path and panel while command-engine exclusion remains held.

Each proof has a provider-owned identity and generation. It binds the resource
and framebuffer token generations and records completion after its phase began.
The coordinator rejects missing, stale, future-dated, or mismatched proof
metadata. The provider remains responsible for authenticating the underlying
physical evidence; valid metadata alone does not prove drain.

Successful stop reaches `STOPPED_RETAINED`. The framebuffer mapping, tokens,
PHY state, and clocks remain owned. There is no release or restart API. Release
requires verified PHY/PLL shutdown, panel and shared-resource restoration,
transaction isolation and drain, and ordered return of memory/resource leases.
Those operations are not implemented by the existing leaf controllers.

Any failure reaches `FAULT_RETAINED`, preserving the failing phase and leaf
diagnostics. No rollback, retry, automatic stop, reset, buffer retirement, or
lease release follows a failure. Later polls of a terminal state make no
callbacks. The platform must retain reservations even if the client times out.

## Native ownership binds clocks, retained memory and controller access

The native owner API in `include/a733_display_native.h` composes the existing
media-clock and display-PLL ownership handoff with a concrete framebuffer
provider. `a733_display_native_init()` accepts the actual completed media-clock,
display-PLL and display IOMMU controllers. Preparation publishes the existing
common clock token through `a733_display_handoff`; it creates no second clock
registry. The original producers and their PCK lease remain retained.

The caller supplies two distinct DEVICE-owned allocations from the existing
memory pool: an immutable XRGB8888 frame and its 32 KiB IOMMU tables. The
request describes the complete frame allocation. The binding authenticates
allocation generations and exact extents, the display master's active READ-only
IOMMU span, every table word, and each CPU page's uncached translation. This
full walk of the tables and frame pages runs before publication and once after
each prepare, request or replay. The validated private mappings remain immutable
across that operation's scanout phases. Each register access
checks only the allocation generations, exact extents and IOMMU generation, so
a table word changed in place is found by the next full walk.
The image owner must exclude CPU aliases and writers throughout the session.
A fault retains both allocations; there is no return to CPU ownership.

Ordered native controller accesses use the common platform register mutex and
verify Device mappings. The binding admits the existing DE, LCD1, VO0 selector,
DSI1, PHY1 and selected host CCU windows. An uncertain access retains the mutex.
One designated privileged FreeRTOS task calls prepare, poll and request through
the native API. The private build fragment `cmake/a733-dsi-native.cmake` adds
these sources to an existing admitted native image.

The image must supply authenticated initial isolation and drain, stable supplies,
remote-writer exclusion, analog-profile provenance and a selected panel's real
power, reset and command-controller sequence. Neither a selected panel nor a
qualified cold PLL profile is provided. Any image that runs the coordinator
needs these physical inputs. Register reads and numeric generations cannot establish
them. The shared retained IOMMU provider must keep all other masters
excluded for the complete session.

The native binding supplies no DE drain or output-quiescence proof. A STOP
request disables DSI and DE, then faults at the independent DE-drain phase with
LCD1, clocks, framebuffer and tables retained. It cannot reach successful stop,
release memory, or authorize another session. Physical signaling, panel reception,
and safe transaction/output drain remain unqualified. No MIPI display is attached
and the panel remains undecided.

## No host check covers the provider and the composed lifecycle

No host check links the actual allocator, IOMMU tables, handoff, coordinator
and leaf controllers to exercise preparation and start, refusal of an invalid
CPU mapping before publication, refusal of a changed live IOMMU mapping before
DE arming, unsupported drain with LCD1 left active and both memory allocations
retained, wrong-task admission, or an uncertain native write that retains the
common mutex. Likewise no host check runs the composed lifecycle (preparation,
start, observation and stop with pending acquisitions and drain proofs), the
resource-token mutation, frame-extent, authority, uncertain-write,
post-write-deadline, reentry, DSI-stop, drain-generation and pending-drain
faults, or the model panel's DCS NOP command. No hardware access or
performance measurement has run.

The provider core and native MMIO adapter compile for freestanding AArch64
against the FreeRTOS headers and cached-port headers. The coordinator object is
4709 bytes. Direct stack frames are 624 bytes for initialization, 48 for
polling and 176 for leaf initialization. Task sizing must also include the
nested controller planners and provider callbacks.

## The standalone DSI application was deleted

<a id="caller-uploaded-immutable-frame-replay"></a>
`apps/dsi-scanout` (`sunstone-a733-dsi-scanout`) was a standalone image that ran
this coordinator with its own board record, launcher, color-bar frame and
two-frame replay over USB0. It was deleted with the other standalone display
applications; an OS display service that runs the coordinator comes in a
separate stream. Its offline evidence remains under
`~/.cache/sunstoneos/evidence/dsi-scanout-application-20261019/` and
`~/.cache/sunstoneos/evidence/display-frame-present-20261019/`. No physical
scanout ran, and no panel is selected or attached.

## Source gap blocks arbitrary-frame streaming

Arbitrary-frame upload and old-slot reuse remain unsupported. The deleted
application's input path committed each of two hashes once, and its USB
completion restored only presentation-request credit, never pixel-write
permission. RCQ completion and a later DE frame-end are reported
observations; they do not prove that the old pixels are no longer being fetched.
The core retirement query therefore refuses every slot.

The pinned references below are already recorded in `sources.lock.json`.
Their cached bytes match the recorded SHA256 values. Linux sources use revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`; they are host references, not
additional native runtime dependencies.

- A733 User Manual V1.00, section 14.3, printed pages 641–642
  (`a733-user-manual-1.00`), describes DE features and RCQ support. It gives no
  layer-address latch timing or pixel-read/prefetch completion rule.
- `de_top.c`, `de_top_check_display_rcq_update_finish_with_clear()`, reports
  RCQ register-update finish. `sunxi_de.c`, `sunxi_de_atomic_flush()`, waits
  for that update. Neither function observes outstanding old-frame reads.
- `sunxi_drm_crtc.c`, `sunxi_crtc_event_proc()`, processes the output timing
  interrupt and calls `sunxi_crtc_finish_page_flip()` only when DE is not busy.
  `sunxi_de_query_de_busy()` uses the DE busy status for DE352. The timing-line
  alternative is selected by DE210, not DE352. Native replay observes DE
  frame-end without this output-interrupt and idle combination. Adding that
  combination alone would still need a source-backed pixel-read completion rule.
- `drm_atomic_helper.c`, `drm_atomic_helper_wait_for_vblanks()` and
  `drm_atomic_helper_wait_for_flip_done()`, document waiting before old
  framebuffer cleanup. The effective BSP
  `sunxi_drm_atomic_helper_commit_tail()` in `sunxi_drm_drv.c` comments out
  its vblank wait and then calls `drm_atomic_helper_cleanup_planes()`.
  The generic helper contract cannot establish the effective BSP's retirement.

A future producer needs a documented event that excludes all old-slot pixel
reads, including prefetch and outstanding memory transactions. It must bind
that event to the precise completed frame identity before granting a new upload.
An unchanged READ IOMMU mapping confines addresses but cannot distinguish two
successive pixel contents at the same address. The native uncached pool's
publication barrier establishes visibility, not retirement. Command pages must
remain immutable, and ambiguous completion must retain all published pixels.

The bounded design would reuse the existing two-slot bank, single outstanding
presentation and copied USB response. It needs one upload copy and one digest
read per padded frame, with the existing 512-byte fragment buffer. It needs no
extra framebuffer, display server or command-page mutation. These are design
budgets; no streaming path is enabled and no streaming throughput is measured.
The conservative query change adds no allocation, copy, MMIO, interrupt or queue
operation. Immutable replay retains its existing bounded polling and deadlines.
No panel is selected or attached, so physical pixels, electrical behavior and
retirement remain unqualified.


The focused source/model check and freestanding AArch64 compile pass under
`~/.cache/sunstoneos/evidence/sol-dsi-stream-1028/`. The model cycles immutable
contents through two to four slots and refuses rewriting before, during and
after replay, after stop, and after faults. The AArch64 object text decreases
from 6,224 to 5,972 bytes, with zero initialized data and BSS in both objects.
An independent Sol 6.1 review found no substantive issue. No native application
caller uses the retirement query; the existing frozen DSI application evidence
remains evidence for immutable replay. This check does not establish physical
scanout or retirement.

Generic pixel timing, connector discovery and selected panel descriptions follow
the [display class contract](display-classes.md). Board wiring and authenticated
panel selection remain separate from the retained scanout ownership contract.

The recorded results of the removed host checks are in [the evidence record](evidence/display-scanout.jsonl).
