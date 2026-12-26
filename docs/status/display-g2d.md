# Display and G2D

The OS image drives mini-HDMI through the display service and exposes the 2D
graphics accelerator (G2D) through a separate application service. MIPI
Display Serial Interface (DSI) and DisplayPort exist as component drivers. The
display service validates fixed-panel DSI timings and reads DisplayPort
hot-plug status from the Type-C provider when alternate mode is enabled, while
both connectors still lack an OS scanout path.

For headless systems, [omit display at build time or skip its task at
boot](../os-image.md#choosing-device-support). On board port 3-1, a RAM boot
with `disable=display` returned `-1` for both output enumeration and the
information query. Physical HDMI scanout still needs a connected monitor.

## Display outputs

| Output | Implemented and host-checked scope | Physical scope |
| --- | --- | --- |
| Mini-HDMI | One privileged OS owner probes hot-plug detect (HPD), requires a complete Extended Display Identification Data (EDID) read and admits 720p and 1080p Consumer Technology Association (CTA) timings in `XRGB8888` or `RGB565`. The service starts on black and page-flips an application surface via the Display Engine (DE) Register Command Queue (RCQ). Host checks cover mode admission, flips, extent remapping, normal shutdown and fault reporting. [Service](../os-device-services.md#display-outputs), [host check](../../checks/display-service.c) | On port 3-3 with no monitor attached, `display-test` returned normally after listing all three connectors, reporting mini-HDMI disconnected and no fault (queue run `1797259233716568780-09fd7ce7`). Sink EDID, active scanout, field interrupts, flip timing and active-output shutdown still need board evidence. |
| LCD (`DSI1`) | The board wires four `DSI1` lanes. Physical layer (PHY), low-power commands, video timing and panel contracts exist as components. The [TCON LCD host check](../../checks/a733-tcon-lcd.py) exercises timing, route setup and controller start and stop. The standalone DSI image and its fixture are retired. [DSI video](../dsi-video.md), [panel contracts](../display-classes.md#the-selected-panel-remains-separate-from-board-wiring) | No panel is selected or connected. Panel commands, electrical signaling, backlight and returning scanout remain open. |
| `TYPEC24` (DisplayPort) | Component source configures a four-lane 5.4 Gb/s link for advertised 720p and 1080p timings, reads sink capabilities over the Auxiliary Channel (AUX) and trains the link before enabling an armed pixel source. Archived host models covered both Type-C orientations and retained faults. The display service reads negotiated HPD only in the opt-in Type-C profile, and the standalone image is retired. [Top-rate design](../designs/displayport-top-rate.md), [model evidence](../evidence/displayport-top-rate.jsonl) | Board revision checks, Type-C negotiation, orientation, HPD, AUX, `COMB0`/SERDES ownership, link training, scanout and normal return remain open. A compatible Type-C DisplayPort monitor is required. |

The HDMI owner maps up to four distinct memory allocations for Input-Output
Memory Management Unit (IOMMU) master 8 (`OS_DISPLAY_MAPPINGS`) and cleans
each cached frame before scanout. Multiple framebuffers inside one allocation
share its mapping. `TCON TV0` field interrupts (Interrupt ID `INTID` 89) wake
the owner to check for a fresh RCQ completion and verify overlay registers.
Any timeout or register mismatch blocks further submissions and retains the
command page and all mapped allocations. Applications must keep submitted
frames immutable through successful shutdown because register updates do not
prove that earlier DE pixel reads have finished.

When shutting down a connected output after a completed flip, the owner queues
a layer disable and waits for a later DE frame-end flag. Unplug or an
unresolved flip skips that step. Even if timing stops during the wait, the
owner mutes HDMI, disables `INTID` 89, stops DE, waits one frame interval and
verifies local DE reset before detaching master 8 and releasing allocations.
If reset or detach fails, the owner retains allocations and returns `-1`.
Power domains 1 and 10 stay powered on.

The owner polls HPD when listing outputs, reading modes and admitting frames.
A low HPD clears cached modes and runs shutdown if scanout is active, so
reconnecting requires a fresh mode set. A brief disconnect between calls can
go unnoticed. See [HDMI owner](../../apps/os/display.c) and
[mapping provider](../../apps/os/display-power.c).

The host model tests repeated flips, the four-allocation limit, stale RCQ
completion, mismatched layer registers, missing field interrupts, disconnect
and reconnect, and failed reset or detach. Physical HPD during scanout,
visible pixels and buffer retirement remain unqualified. A physical test needs
a monitor preferring 1080p60 to verify color bars, flips and active-output
shutdown. DSI and DisplayPort need OS owners combining panel or Type-C control
with scanout and teardown.

For [HDMI audio playback](../../include/sunstone_audio_stream.h), set a video
mode first, then call `ss_hdmi_audio_reserve` for each period of a 48 kHz
stereo signed 16-bit Pulse-Code Modulation (PCM) stream. The Direct Memory
Access (DMA) task borrows the HDMI audio sampler only when sink EDID
advertises compatible audio. Video flips can continue during playback. Stop
audio before changing modes or calling `ss_display_off`. If either owner
detects unplug, display blocks new flips and holds framebuffers until the
audio sampler returns and video shutdown finishes. The host model checks audio
packet enables, mute, clock gating and unplug during playback. Run
[the display test with PCM input](../i2s.md#hdmi-output) against an HDMI
receiver to verify audio output and end-of-stream drain.

## G2D

The [OS G2D service](../g2d-os.md) runs one job at a time at 300 MHz, waits on
`INTID` 83 and translates buffers through IOMMU master 10. Before constructing
an RCQ page, the command builder rejects overlapping or wrapping CPU spans.
See [command admission evidence](../evidence/display-command-admission.jsonl).

| Operation | Board-demonstrated scope on port 3-1 unless noted |
| --- | --- |
| JPEG decode to scaled color | Video Engine 0 (`VE0`) decoded a saved 1920 × 1080 4:2:2 JPEG. Packing active rows into the `YU12` buffer read by G2D took 866 µs of the 13.648 ms decode. All 129,600 `ARGB` words matched the CPU calculation from those planes. [Frame 32](../evidence/display-g2d.jsonl) `1797982055395693644-c9bf8b12`. |
| `VE0` restart with G2D active | [Alternating 1080p replay](../g2d-os.md#reusing-both-surfaces-across-a-decoder-restart) verified 60 frames over two opens. Decode through conversion averaged 20.454 ms and peaked at 21.646 ms. Including Cyclic Redundancy Checks (CRCs) and restart, replay took 1.811 s (33.12 frames/s). [Record](../evidence/display-g2d.jsonl) `1797923489883984439-f3efc280`. |
| Open, close and fill | Returning open and close. `ARGB8888` fill matched the expected CRC and completed 11.5 µs after launch. |
| Blit | Two jobs in one session, including `ARGB8888` to `BGRA8888`. The blender zeroes fully transparent pixels. With rectangle cache maintenance, owner times were 1,031 µs for the first blit (including 359 µs for IOMMU attach) and 106 µs for the warm blit. |
| Padded 1080p blit | Three copies from the center of a 2560 × 1440 source to a 1920 × 1080 output used independent strides of 10,368 and 7,744 bytes. Engine time was 7.814–7.817 ms per copy, and every pixel and padding word matched across buffer changes. [Evidence](../evidence/display-g2d.jsonl) `1798052119998292600-731c2db2`. |
| Rotate | Exact 96 × 40 `ARGB8888` rectangle at 0, 90, 180 and 270 degrees, including alpha-zero pixels (use 0 degrees for an exact 32-bit pixel copy). On port 3-3, [horizontal, vertical and combined flips](../g2d-os.md#first-rotate-stage) at 0 degrees preserved every byte, while a blit between flips cleared transparent pixels. Both allocations were released after close. |
| Flips after a 90-degree clockwise turn | On port 3-3, [horizontal and vertical flips](../g2d-os.md#flips-after-a-clockwise-quarter-turn) reversed output columns and rows respectively. Both 40 × 96 `ARGB8888` images matched every pixel. |
| `NV16` conversion | All four BT.601 and BT.709 range tables matched the model for 640 × 480 `NV16` to `ARGB8888` at about 1,050 µs. Downscales to 320 × 240 and 224 × 224 matched on identical-row frames. On port 3-3, [varying rows at 640 × 480](../g2d-os.md#nv16-scaling-with-varying-rows) matched every word at 224 × 224 using Lanczos vertical luma and linear vertical chroma filtering. |
| Planar 4:2:0 conversion | `YU12` (`I420`) to `ARGB8888` matched BT.601 full-range colors and all guard bytes at 128 × 128 and 64 × 64. The first job took 336.583 µs (including 117 µs attach) and the second took 134.667 µs. See `1797918681502834857-ac16a83e`. |
| Packed 4:2:2 conversion | At 640 × 480, only the selected `YUYV`, `UYVY`, `YVYU` or `VYUY` byte order matched every even pixel and both sampled rows. On port 3-3, [generated `YUYV` frames](../g2d-os.md#packed-conversion-stage) from 640 × 480, 1920 × 1080 and 160 × 120 matched every word at 224 × 224. Enlarging 160 × 120 took 224.708 µs from submission to completion. |

See [board records](../evidence/display-g2d.jsonl).

The G2D host check models argument refusals, timeouts, cache maintenance and
shared mixer and rotator interrupts. The owner holds each source and
destination allocation in the memory ledger through completion and cache
handback, retaining those holds if stop fails while hardware may still read or
write memory. Fault recovery during mixed operation, additional RGB byte
orders, `NV16` coarse decimation and live camera conversion still need board
evidence. The [planar conversion path](../g2d-os.md#camera-frame-conversion)
accepts `VE0`'s `YU12` output with an even height and compatible pitch
(tightly packed rows require a width divisible by 8). On port 3-1, the decoder
rejected an incomplete JPEG in 529.333 µs before submission without modifying
either guarded surface, and all 60 valid frames passed across two decoder
sessions at 32.95 frames/s including checks and restart
([record](../evidence/display-g2d.jsonl) `1797925536772434134-8b7f96a0`).
Port 3-1 scaled a [recorded NV12 frame](../g2d-os.md#nv12-replay-with-independent-strides)
with unequal plane strides. All 480 × 270 pixels matched and the borders
remained intact ([record](../evidence/display-g2d.jsonl) `1798323248562920691-4a0007ea`).
Additional scale ratios and sustained live input need qualification.
YUV rotation remains unsupported.

## Evidence

Related design records are [command span validation](../designs/display-command-admission.md) (`docs/evidence/display-command-admission.jsonl`) and [DisplayPort top rate](../designs/displayport-top-rate.md) (`docs/evidence/displayport-top-rate.jsonl`).

Board results are records in `docs/evidence/display-g2d.jsonl`. Add new entries with `tools/evidence.py add`.
