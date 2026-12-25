# Display and G2D

The OS image drives mini-HDMI through the display service and exposes G2D through
a separate application service. DSI and DisplayPort have component drivers.
The service checks fixed-panel timings and reads DisplayPort hot plug from
the Type-C provider when alternate mode is enabled. Both connectors lack a
scanout path.

For headless deployments, [omit display at build time or skip its task
at boot](../os-image.md#choosing-device-support). On port 3-1 the RAM boot
with `disable=display` returned `-1` for both output enumeration and the
information query. Physical scanout still needs a connected monitor.

## Display outputs

| Output | Implemented and host-checked scope | Physical scope |
| --- | --- | --- |
| Mini-HDMI | One OS owner probes hot plug, requires a complete EDID read and admits 720p and 1080p CTA timings with XRGB8888 or RGB565. The service starts with black and flips an application surface through the display engine's register command queue. The host check covers mode admission, flips, extent remapping, normal shutdown and fault reporting. [Service](../os-device-services.md#display-outputs), [host check](../../checks/display-service.c) | On port 3-3 with no monitor, `display-test` returned normally after listing the three connectors, reporting mini-HDMI disconnected and no fault (queue run `1797259233716568780-09fd7ce7`). Sink EDID, active scanout, field interrupts, flip timing and active-output shutdown still need board evidence. |
| LCD (DSI1) | The board routes four lanes. PHY, commands, video timing and the panel contracts are implemented as components. The [TCON LCD host check](../../checks/a733-tcon-lcd.py) exercises timing, route setup and controller start and stop. The composed standalone image and its fixture are retired. [DSI video](../dsi-video.md), [panel contracts](../display-classes.md#the-selected-panel-remains-separate-from-board-wiring) | No panel is selected or attached. Panel commands, signaling, backlight and returning scanout remain open. |
| TYPEC24 (DisplayPort) | Retained component source programs a four-lane 5.4 Gb/s link for advertised 720p and 1080p timings, reads sink capabilities over AUX and trains the link before starting an armed pixel source. Archived host models cover both orientations and retained fault handling. The display service reads negotiated hot plug only in the opt-in Type-C profile. The standalone image is retired. [Top-rate design](../designs/displayport-top-rate.md), [model evidence](../evidence/displayport-top-rate.jsonl) | Actual board revision, Type-C negotiation, orientation, HPD, AUX and COMB0/SERDES ownership, link training, scanout and return remain open. A suitable Type-C sink is required. |

The HDMI owner holds up to four distinct allocations for IOMMU master 8 and
cleans each frame unless it is uncached. Multiple frames within one allocation
share its mapping. TCON TV0 field interrupts (INTID 89) wake the owner to check
for a fresh command queue completion and verify the layer registers.
A timeout or mismatched register blocks further submissions and retains
the command page and every mapped allocation. Applications keep submitted
frames immutable through shutdown because the register updates do not
establish that earlier pixel reads have finished.

For a connected output with a completed flip, shutdown queues a layer
disable and waits for a later display engine frame end. Unplug or an
unresolved flip skips this step. Even if timing stops during the wait,
the owner proceeds to mute HDMI, retire the field interrupt and stop
the display engine. It waits one frame interval and verifies local reset
before detaching the IOMMU master and releasing allocations. A failed
reset or detach retains the allocations and returns a shutdown failure.
Power domains 1 and 10 stay on.

The owner samples the hot-plug signal when listing outputs, reading modes
and admitting a frame. A low signal clears the saved modes and triggers
shutdown if scanout is active. After reconnection the application must set
a mode again. A disconnect between samples can go undetected.
[HDMI owner](../../apps/os/display.c), [mapping provider](../../apps/os/display-power.c)

The host model covers repeated flips, allocation capacity, stale completion,
incorrect layer address, missing frame interrupts, disconnect and reconnect,
and failed reset and detach. Hot plug
during scanout, physical pixels and buffer retirement
remain unqualified. A connected-sink run needs a monitor preferring 1080p60
to verify the bars, flips and active-output shutdown. DSI and DisplayPort
need OS owners that compose their panel or Type-C provider with scanout and
shutdown.

For [HDMI playback](../../include/sunstone_audio_stream.h), set a video
mode first. Use `ss_hdmi_audio_reserve` for each part of a 48 kHz stereo
stream with signed 16-bit samples. The DMA task borrows the sampler only
when the sink advertises compatible audio. Flips may continue. Stop playback
before changing modes or turning video off. If either task detects unplug,
the display service blocks new flips and keeps the frames until the sampler
returns and video shutdown succeeds. The host model checks audio packet
transmission enables, mute, clock gating and unplug during playback.
Use [the display test with PCM input](../i2s.md#hdmi-output) to verify
the signal and the end of playback at a receiver.

## G2D

The [OS service](../g2d-os.md) submits one job at a time at 300 MHz and waits for
INTID 83. It uses IOMMU master 10. The command builder checks CPU span overlap
and address wrap before construction. [Command admission evidence](../evidence/display-command-admission.jsonl)

| Operation | Board-demonstrated scope on port 3-1 unless noted |
| --- | --- |
| JPEG decode to scaled colour | VE0 decoded a saved 1920 × 1080 4:2:2 JPEG. Packing the active rows into the YU12 buffer read by G2D took 866 µs of the 13.648 ms decode. All 129,600 ARGB words matched the CPU calculation from those planes. [Frame 32](../evidence/display-g2d.jsonl) `1797982055395693644-c9bf8b12`. |
| VE0 restart with G2D active | [Alternating 1080p replay](../g2d-os.md#reusing-both-surfaces-across-a-decoder-restart) verified 60 frames over two opens. Decode through conversion averaged 20.454 ms and peaked at 21.646 ms. Including CRCs and restart, replay took 1.811 s (33.12 frames/s). [Record](../evidence/display-g2d.jsonl) `1797923489883984439-f3efc280`. |
| Open, close and fill | Returning open and close. ARGB8888 fill matched the expected CRC and completed 11.5 µs after launch. |
| Blit | Two jobs in one session, including ARGB8888 to BGRA8888. The blender zeroes fully transparent pixels. With rectangle cache maintenance the measured owner times were 1,031 µs for the first blit, including 359 µs for IOMMU attach, and 106 µs for the warm blit. |
| Padded 1080p blit | Three copies from the center of a 2560 × 1440 source to a 1920 × 1080 output used independent strides of 10,368 and 7,744 bytes. The engine took 7.814–7.817 ms per copy. Every pixel and padding word matched as the physical buffers changed. [Evidence](../evidence/display-g2d.jsonl) `1798052119998292600-731c2db2`. |
| Rotate | Exact 96 by 40 ARGB8888 rectangle at 0, 90, 180 and 270 degrees, including alpha-zero pixels. Use 0 degrees for an exact copy of data carried in 32-bit pixels. On 3-3, [horizontal, vertical and combined flips](../g2d-os.md#first-rotate-stage) at zero degrees preserved every byte. A blit between flips cleared transparent pixels. The application released both allocations after close. |
| Flips after a 90-degree clockwise turn | On 3-3, [horizontal and vertical flips](../g2d-os.md#flips-after-a-clockwise-quarter-turn) reversed output columns and rows respectively. Both 40 by 96 ARGB8888 images matched every pixel. |
| NV16 conversion | All four BT.601/BT.709 range tables matched the model for 640 by 480 NV16 to ARGB8888 at about 1,050 µs. Downscales to 320 by 240 and 224 by 224 matched on a frame with identical rows. On 3-3, [varying rows at 640 by 480](../g2d-os.md#nv16-scaling-with-varying-rows) matched every word at 224 by 224 with Lanczos vertical luma and linear vertical chroma filtering. |
| Planar 4:2:0 conversion | YU12 to ARGB8888 matched both BT.601 full-range colours and all guard bytes at 128 by 128 and 64 by 64. The first job took 336.583 µs including 117 µs for attach. The second took 134.667 µs. See `1797918681502834857-ac16a83e`. |
| Packed 4:2:2 conversion | At 640 by 480, only the requested YUYV, UYVY, YVYU or VYUY order matched every even pixel and both sampled rows. On 3-3, [generated YUYV frames](../g2d-os.md#packed-conversion-stage) from 640 by 480, 1920 by 1080 and 160 by 120 matched every word at 224 by 224. The 160 by 120 enlargement took 224.708 µs from submission to completion. |

[Board records](../evidence/display-g2d.jsonl)

The G2D operation check models refusals, timeouts, cache maintenance and shared
mixer/rotator interrupts. The owner holds each source and destination
allocation in the ledger through completion and cache handback. A failed
stop retains the holds while the hardware may still access the buffers.
Recovery from a fault during mixed operation, more RGB byte orders,
NV16 coarse decimation and live camera conversion still
require physical evidence. The [planar conversion path](../g2d-os.md#camera-frame-conversion)
accepts the JPEG decoder's YU12 (I420) output with an even height and
suitable pitch. Tightly packed rows require a width divisible by eight.
On 3-1 the owner rejected an incomplete JPEG in 529.333 µs before
submission. The previous answer and both guarded surfaces were unchanged.
The full second frame succeeded and all 60 frames passed across two
decoder sessions at 32.95 frames/s including checks and restart.
[Record](../evidence/display-g2d.jsonl) `1797925536772434134-8b7f96a0`.
Qualify additional scale ratios and sustained live input.
NV12 input and YUV rotation remain unsupported.

## Evidence

Designs: [command span validation](../designs/display-command-admission.md) (`docs/evidence/display-command-admission.jsonl`) and [DisplayPort top rate](../designs/displayport-top-rate.md) (`docs/evidence/displayport-top-rate.jsonl`).

Board results are records in `docs/evidence/display-g2d.jsonl`; add one with `tools/evidence.py add`.
