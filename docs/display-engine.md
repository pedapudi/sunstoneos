# A733 display engine: one immutable RGB framebuffer

The native display-engine driver programs a full-frame linear XRGB8888
surface for LCD1 and DSI1, or a 720p RGB565 surface for TV0 or TV1. Retained
bindings supply the memory and platform authority. Host checks exercise the
register sequence and immutable replay. Physical scanout remains unqualified.

The implementation is in `drivers/display/a733_display_engine.c`, with its
interface in `include/a733_display_engine.h`. It allocates no memory, starts no
task, and reads no framebuffer bytes through the CPU. A privileged FreeRTOS
owner supplies bounded MMIO, time, barrier, and admission callbacks.

## The pixel path uses UI channel 3 and display output 1

The source identifies A733 as display-engine generation 0x352. Its channel
configuration 0 assigns UI channel 3 alone to display output 1. The native
profile follows that configuration:

`mapped framebuffer → UCH3 layer0 → scaler/CSC bypass → blender1 pipe0 → LCD1 → DSI1`

All offsets below are relative to display-engine base `0x05000000`.

| Component | Offset and configuration |
| --- | --- |
| UCH3 | Channel base `0x220000`, physical UI channel ID 3, source channel ID 6 |
| Overlay | `0x221000`, layer0 enabled; layers1–3 disabled |
| Channel color conversion | `0x220800`, enable bit0 must be clear |
| VSU8 scaler | `0x224000`, enable bit0 must be clear |
| Channel-to-output route | `0x802c[15:12]=1` |
| Output1 port0 route | `0x8034[3:0]=11`, the UI-channel encoding `8+3` |
| Blender1 | `0x2a1000`, pipe0 uses port0, opaque source-over composition |
| Output1-to-TCON route | `0x8010[7:4]=1`, selecting LCD1 |
| Output1 dimensions | `0x8148`, width-minus-one and height-minus-one |
| Output1 control | `0x8140`, one pixel per cycle, progressive, interrupts disabled |
| Output1 line buffer | `0x8054=0x1000` |

The Linux source partitions the shared line buffer as `0x2000` for output0 and
`0x1000` for output1. This implementation uses that partition. An older U-Boot
implementation assigns `0x3000` to a sole active output; that policy is not used.
The native driver excludes both display outputs while it owns the DE.

UCH3 has no AFBD or TFBD compressed-buffer decoder in the pinned source tables.
Its scaler and color conversion remain bypassed. The driver also requires the
output1 gamma matrix, gamma/test-color control, color-temperature correction,
demo/skin controls, dithering, smart backlight processing, and CRC controls to
be disabled. It verifies their control registers before each action. The source
lists no output1 debanding block. Cold/reset provenance must establish that
other channels, writeback, offline composition, and queued register updates
cannot run; inactive output bits alone do not establish that condition.

## Address admission preserves the framebuffer lifetime

XRGB8888 means little-endian bytes B, G, R, X. The overlay uses format encoding
4, global alpha 255, and no crop, scaling, premultiplication, interlace, or
downsampling. Each row starts at `device_address + row * pitch`; pitch is a
32-bit byte count. The top address consists of a 32-bit low word and an 8-bit
high field. Bottom-field addresses remain zero.

The planner requires four-byte address and pitch alignment, pitch at least
`4 * width`, and a nonzero surface owner. It checks both the complete padded
image, `pitch * height`, and the final pixel byte address,
`device_address + (height - 1) * pitch + 4 * width - 1`. The supplied mapping
must contain the padded image and fit entirely below the 40-bit address limit.
All multiplication and range checks use 64-bit arithmetic.

These calculations bound the programmed rows. They do not establish hardware
burst overfetch behavior. The memory authority must authenticate sufficient
mapped padding for actual fetch bursts, address translation, IOMMU policy, and
cache visibility. The device address can be an IOVA under that policy; it is
never inferred from a CPU pointer. The source address fields do not establish
that every 40-bit address is reachable on this board.

The surface and its padding become immutable before admission. The owner must
retain the allocation, mapping, cache state, and lease through every driver
state, including errors and local disable. The component has no release or
replacement API. A separate authority must prove that transactions have drained
before reclaiming memory or clocks.

## Startup programs an inactive producer before LCD1 starts

Timing admission calls the existing [LCD1 planner](tcon-lcd.md), which composes
the [DSI video planner](dsi-video.md). The profile therefore inherits its
four-lane, continuous-clock, progressive timing limits and exact clock
relationships. The driver neither measures nor changes clocks. The production
owner must bind the same timing and actual clock evidence to DE, LCD1, and DSI1.

The source driver normally uses a register command queue, or RCQ, to transfer
register images from memory. It also provides `FORCE_ATOMIC_FLUSH`, which copies
those images directly through AHB. The native component uses that direct path
only while the producer and LCD1 are inactive. It requires no RCQ allocation
and submits no register queue request.

`PREPARE` authenticates ownership and reads the initial controls. It writes the
published overlay and blender register blocks, reads each write back, installs
the shared routes, and programs output size and line-buffer depth. It sets
the source-defined MBUS urgency depth to 2048 and clears output1 RCQ header
address/length. Shared writes preserve unrelated fields. Conflicting TCON
routes cause refusal instead of changing another output's route.

The overlay and blender layer bits are set during preparation, while output1
global enable remains clear. `READY` therefore describes an inactive configured
producer. `START` reauthenticates the memory and display resources, enables
output1 automatic clock control, and then enables the DE producer. Its `ARMED`
result allows the separately authenticated LCD1 start. It does not establish
that the panel has received pixels.

Before these actions, the platform owner must establish stable power, clocks,
released resets, and recovery. The driver verifies internal DE reset/clock bits
`0x10010` at offsets `0x8000`/`0x8004`, and MBUS bits `0x11` at `0x8008`.
It performs no reset, CCU, pin, power-domain, or IOMMU writes. Ownership excludes
all other writers to the complete shared words and all autonomous RCQ users.

## Shutdown preserves clocks and memory until independent drain evidence

`OBSERVE` checks ownership and controls, then records the raw output1 status
word at `0x8144`. It does not acknowledge write-one-to-clear flags. The source
defines frame-end, RCQ-finish, and RCQ-accept flags, but its DE error flag mask
is zero. This component makes no comprehensive error-detection claim from that
status word. Platform IOMMU faults and LCD/DSI underflow remain separate checks.

The display coordinator first stops the DSI instruction engine while its pixel
feed remains available. It can then request DE `STOP`, which clears output1
global enable and verifies the write. Automatic clock control, all resource
leases, the programmed framebuffer, and its mapping remain held. The terminal
state is `DISABLED_RETAINED`.

Neither a cleared enable bit nor frame-end proves that the DE has stopped
accessing memory. The memory/platform authority must establish transaction
drain independently before the [LCD1 stop contract](tcon-lcd.md) can be met.
The source inspected here does not supply a sufficient drain proof. That
platform completion mechanism remains required work.

Preparation, startup, status observation and shutdown perform at most one
admission, MMIO or barrier callback per poll. Each operation checks the
monotonic absolute deadline before and after its callback. A word whose mask
covers all 32 bits is written without a preceding read, because none of its
current bits survive; its readback still verifies the written value. An uncertain write,
failed readback, callback failure, clock regression, deadline, or reentry ends
in `FAULT_RETAINED`. There is no automatic rollback, reset, retry, or release.
Terminal states perform no callbacks.

## Host checks compare the register images against the published driver

The primary register reference is the published Linux display driver at
[revision 2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/drm/sunxi_device/hardware/lowlevel_de).
Relevant files are `sunxi_de.c`, `de_top.c`, and the overlay, blender, scaler,
CSC, gamma, dither, smart-backlight, and CRC modules and platform tables.
The A733 User Manual V1.00, section 14.3, describes DE capabilities but does
not provide its register map. Source hashes are in `sources.lock.json`.

The overlay, blender and top register images for preparation, start and stop
follow the source functions for ordinary and padded pitch, high address bits,
the 40-bit boundary and the burst/loose-RGB666 timing profile.
The [display-engine host check](../checks/a733-display-engine.py) compares
the register images against the pinned source functions.

The driver has two intentional control differences from the source: producer
and automatic-clock enable are deferred until `START`; automatic-clock control
remains enabled after `STOP` pending external drain. The source blender blocks
overlap at one word; the native AHB copy writes that identical word once.
No other register-image difference is accepted.

The driver rejects bad address or timing, denied authority, an active RCQ,
enabled bypass blocks, conflicting routes, uncertain writes, readback mismatch,
missed post-write deadlines, clock regression, reentry and stop while busy.
The host check exercises register refusal and fault retention. It also builds
the freestanding AArch64 object and records its size and stack usage.

## Complete display support requires further work

Required follow-ons include physical fetch and scanout qualification,
independent DMA drain, an application that streams through the replay ring,
physical qualification of slot retirement, interrupt-driven completion and
recovery.
Further profiles must cover the remaining formats, layers, channels, scalers,
color processing, compression, dual outputs, HDMI/eDP routes, writeback, and
other supported display modes. The immutable RGB plane is one implemented
component of full board support.

<a id="de352-replay-over-a-ring-of-two-to-four-frames"></a>

## DE352 replay over an immutable frame ring

The optional replay operation uses a fixed ring of at least two page-rounded
frames, with one 4 KiB command page after the frame bank for each slot. The surface
mapping must equal `n` times the sum of the frame size and 4 KiB. Every frame
has the same format, pitch and dimensions. Each command page contains an
aligned pair of 16-byte RCQ headers and a 32-byte-aligned source word. One
header copies the selected frame's low address into UCH3 layer0 at DE offset
`0x221010`; the second is inactive. The ring stays below a 4 GiB IOVA
boundary, so the unchanged high address is zero. No caller supplies an
arbitrary register destination or command stream.

One mapping size can satisfy that equation for more than one frame size. For
example, four frames of size `f` fill the same bytes as two frames of size
`2f + 4096`. Under the wrong reading, a frame slot would cover command pages,
or a command header address would point into pixel data. The configuration
therefore fixes the frame size before the engine starts:

- A nonzero `ring_frame_bytes` in `struct a733_de_config` is the frame size.
  `a733_de_init()` derives `n` from the mapping and refuses the configuration
  unless the frame is page aligned, covers the padded surface, and fills the
  mapping with at least two slots. Every slot and command page must fit
  below 4 GiB. The configuration must also supply RCQ submission.
- Zero selects the original two-frame bank, whose layout is unchanged. The
  frame size is then the mapping size minus 8 KiB, divided by two.

`a733_de_replay_request()` accepts only that frame size and refuses every
other reading of the mapping. The engine has no CPU
view of the ring, so the owner's admission callback must check the published
command pages with `a733_de_ring_valid()` for the configured frame size before
`START`.

`a733_de_ring_build()` constructs the command pages before publication, and
`a733_de_ring_valid()` checks every command-page byte for a given slot count.
`a733_de_replay_build()` and `a733_de_replay_valid()` do the same for the
two-frame bank. The native binding validates the canonical two-frame pages and
the complete bank's immutable READ mapping.
`a733_display_native_replay()` passes through the existing source/token handoff
and display coordinator, preserving media-clock, PLL, PCK and framebuffer-bank
ownership. One presentation may be pending at a time.

The update follows the pinned DE352 source rather than its DE201 double-buffer
fallback. It clears stale finish/frame-end flags using the published W1C rule,
programs the RCQ header address and 32-byte length, and publishes those writes.
The busy test, RCQ control read and update write form one bounded transaction
under the shared register mutex and existing FreeRTOS critical section. A busy
sample from an earlier task poll cannot authorize submission. Idle returns
pending without writing. Fresh RCQ finish completes the register copy; a cleared
and subsequently observed DE frame-end flag records a later controller frame
boundary. Readback also checks the selected address.

Frame-end latches on every frame while the output scans out, so a frame
boundary can fall between a W1C clear and its readback. A stale RCQ-finish flag
at the readback before submission is a verify fault. A frame-end flag at that
readback is ignored, because no later step depends on it. A frame-end flag at
the readback after the post-RCQ clear sends the operation back to that clear.
Frame-end therefore counts only after a readback has shown it clear, and a flag
that never clears ends at the request deadline as a time fault.

### Replay advances through ready operations before returning to its owner

A replay poll runs consecutive register operations until it reaches a
hardware wait, a frame-end clear retry or a terminal state. Submission still
requires a busy observation and completion still requires a fresh frame-end.
The GPU-to-HDMI owner finishes its IOMMU fault scan and starts replay in the
same task turn. IOMMU open validates the private page tables before enabling
DE translation. The owner checks its lease and mapping identity on replay and
verifies the immutable RCQ pages before publishing the bank.

The retained HDMI application samples hardware status on the scheduler tick
during pending replay. Direct completion interrupt delivery still needs an
admitted route and retirement procedure. The vendor Linux driver polls RCQ
finish in `sunxi_de_atomic_flush()` and uses timing-controller interrupts for
vertical blanking events. Both behaviors are in the pinned display driver
linked above.

At nominal 720p60, every frame spans 16.67 ms. The GPU-to-HDMI observation
records when software sees RCQ finish and the later DE frame-end. Differences
between consecutive frame-end timestamps measure completed replay cadence
under that workload. The timestamps identify controller observations.
Physical output also depends on HDMI negotiation, electrical timing and
sink behavior. The retained GPU-to-HDMI image requires a monitor and a
supervisor with whole-board power removal for recovery.
[GPU-to-HDMI preparation](history/gpu-display-preparation-20261213.md).

### Published frames remain immutable until retirement can be proved

`a733_de_replay_writable()` always returns zero. RCQ finish establishes a
register update. The subsequent address readback and DE frame-end establish
observations of the controller. They do not establish completion of outstanding
pixel reads or prefetch from the previous slot. Every published frame therefore
remains immutable throughout replay, `STOP` and faults. The selected slot records
the completed presentation request; it does not grant permission to rewrite any
other slot.

The [DSI source audit](display-scanout.md#source-gap-blocks-arbitrary-frame-streaming)
records the missing retirement condition. The ring stays mapped READ, owned and
retained. An uncached publication barrier or a cached clean to the point of
coherency establishes visibility of new data; neither establishes completion of
old device reads. Independent transaction-drain evidence also remains required
for `STOP`.

Replay source authority remains Linux revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`: `de_top.c`, `de_base.h`,
`sunxi_de.c`, `sunxi_drm_crtc.c`, `sunxi_drm_drv.c` and `drm_atomic_helper.c`,
with hashes in `sources.lock.json`. Failed admission, uncertain submission,
readback mismatch, stale completion or deadline retains the bank and resources.
The driver preserves immutable contents through replay and grants no rewrite
permission. It refuses these requests.

- invalid slot counts and ring geometry at initialization;
- `START` over command pages that do not match the configured ring;
- a four-slot ring read as two slots, and a two-slot bank read as four slots,
  before and after the first replay;
- requests while a replay is pending, after `STOP`, and after deadline and
  stale-completion faults.

The host checks exercise ring geometry, stale completions, deadlines and
rewrite refusal. They cover replay through rings of two to seven slots.
The GPU-to-HDMI application presents a sealed two-frame bank. The DSI
application declares its frame size in the selected replay profile.

The recorded results of the removed host checks are in [the evidence record](evidence/display-engine.jsonl).
