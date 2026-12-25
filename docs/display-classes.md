# Display timing, connector and panel contracts

A display pipeline turns pixels in memory into timed video signals on a cable
or panel flex. In SunstoneOS, a display mode (`struct sunstone_display_mode`)
describes pure pixel timing. It specifies the exact pixel clock (`pixel_hz`),
active width and height, horizontal and vertical front porches, sync pulse
widths, back porches, and sync-polarity or interlaced flags. Front porch, sync
pulse and back porch form the blanking intervals around the visible pixels on
each scanline and frame. A mode struct intentionally excludes serializer type,
framebuffer pixel format, supply voltage and Phase-Locked Loop (PLL) operating
point. Calling `sunstone_display_refresh` returns the exact rational refresh
rate as `pixel_hz` divided by `(htotal × vtotal)`. Interlaced modes preserve
their encoded field geometry, and all current native output profiles refuse
them.

The public types and connector helpers live in
[`include/sunstone_display.h`](../include/sunstone_display.h). The contract
distinguishes four connector kinds (`SUNSTONE_DISPLAY_HDMI`,
`SUNSTONE_DISPLAY_DP`, `SUNSTONE_DISPLAY_DSI` and
`SUNSTONE_DISPLAY_PARALLEL`). Parallel panel descriptions carry a `bus_width`
(16, 18 or 24 bits) with zero serial lanes. No parallel output route or native
parallel controller adapter is implemented or qualified.

## Discovered modes pass a separate hardware check

External monitors advertise supported timings through Extended Display
Identification Data (EDID). The parser in
[`drivers/display/sunstone_edid.c`](../drivers/display/sunstone_edid.c)
accepts complete digital EDID 1.3 or 1.4 records. The 128-byte base block
carries an 8-bit extension block count, so EDID 1.4 can advertise up to 255
extension blocks without block maps (256 blocks, or 32,768 bytes total). See
[VESA Enhanced EDID, Release A, revision 2, section 2.2 and table 3.1](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/3X/b/b/bb5ea9561337ca1921f1380e85b1ab7d99b69483.pdf#page=21).

The parser verifies record length, every 128-byte block checksum, Consumer
Technology Association (CTA) extension boundaries and the separate DisplayID
checksum. It invokes a caller visitor in record order for base and CTA
detailed timings, common integer-rate CTA Video Identification Codes (VICs),
and DisplayID I/VII detailed timings, including duplicate entries. The summary
struct (`struct sunstone_edid_info`) counts skipped timing encodings, unknown
extensions, HDMI vendor support, maximum TMDS clock and 48 kHz 16-bit stereo
Linear PCM (`lpcm48_stereo`) audio support. Standard and established timings
are counted as skipped because decoding them requires a separate Display
Monitor Timings table or formula.

The connector layer in
[`drivers/display/sunstone_connector.c`](../drivers/display/sunstone_connector.c)
detects attachment, reads complete EDID records and filters timings against a
hardware validity callback. Calling `sunstone_display_get_modes` samples
attachment both before and after reading EDID so a cable swap mid-read is
rejected. The resulting `struct sunstone_display_modes` inventory borrows
either the caller's EDID scratch buffer or a fixed panel's static mode array.
Callers must leave those EDID bytes unmodified while using the inventory.
Iterate over modes with `sunstone_display_visit_modes`, or select a mode with
`sunstone_display_choose`.

Each inventory binds to a connector port and a monotonically increasing local
generation number. Any detected disconnect or provider hot-plug event change
increments that generation and invalidates older inventories. Interrupt-driven
providers supply an `event_generation` counter that catches brief disconnect
and reconnect cycles between polls. Poll-only providers report `0` and can
miss unplug pulses between samples. The OS HDMI service uses its own hot-plug
and EDID state machine described in the final section.

When callers pass an explicit timing to `sunstone_display_choose`, it never
silently falls back to a different timing. When `requested` is `NULL`, it
checks modes marked `SUNSTONE_MODE_PREFERRED` first and then all remaining
advertised modes. Mode admission checks hardware constraints only and programs
no clocks. The native DisplayPort component validates the requested timing as
it reads every advertised EDID block, keeping the first two blocks (256 bytes)
for diagnostics. Both HDMI and DisplayPort admit progressive CTA timings for
720p at 50 or 60 Hz (VIC 19 and 4) and 1080p at 24, 25, 30, 50 or 60 Hz (VIC
32, 33, 34, 31 and 16).

For MIPI Display Serial Interface (DSI) panels, `a733_dsi_panel_timing` in
[`drivers/display/a733_display_modes.c`](../drivers/display/a733_display_modes.c)
accepts explicit high-speed (`hs`) and low-speed (`ls`) clock rates and runs
the timing through the DSI PLL, DSI video packet and LCD Timing Controller
(`TCON_LCD1`) planners. Unsupported geometry, lane count, lane map, polarity,
clock ratios or transport flags return specific `enum sunstone_display_mode_status`
refusal codes. The Orange Pi Zero 3W board wires four lanes from `DSI1`, whose
timing controller `TCON_LCD1` supports up to 1080p60 (A733 User Manual V1.00,
section 15.1.1). Validation selects no clock or voltage operating point.

## The selected panel remains separate from board wiring

A `struct sunstone_panel` description separates panel behavior from board
routing. It lists supported timing modes, serial lane count (or parallel bus
width), pixel format (`SUNSTONE_PANEL_RGB888` or `SUNSTONE_PANEL_RGB666_LOOSE`),
transport flags, ordered `prepare`, `enable` (post-video) and `unprepare`
step lists, and named power, GPIO and backlight resource strings. The bounded
sequencer (`sunstone_panel_sequence_init` and `sunstone_panel_poll`) executes
one provider step per poll and stops permanently on any failure. The platform
provider resolves resource names to actual regulators and pins, enforces
absolute microsecond deadlines, tracks asynchronous command completion and
waits out delays. No voltage or GPIO number is guessed from a panel's name.

The board description records the LCD connector as four-lane `DSI1` with
`panel = NULL` because no panel is fitted. Native setup checks the panel
identity and exact transport timing against that board description. Low-level
callers outside a board description require external authorization. In the OS
display service, `ss_display_outputs` reports the LCD connector as
`SS_DISPLAY_UNAVAILABLE` (with `ss_display_info` reporting `fault_detail` set
to `SS_DISPLAY_PANEL_MISSING`, `SS_DISPLAY_PANEL_TIMING` or
`SS_DISPLAY_PANEL_SEQUENCE`), while `ss_display_modes` validates and returns
any configured panel's compatible timings through `a733_dsi_panel_timing`. No
OS provider currently runs panel power or command sequences.

Two panel descriptions adapted from Linux exercise the host interface, namely
`sunstone_panel_innolux_p079zca` and `sunstone_panel_lg_lh500wx1_sd03`.
Neither panel is fitted or physically qualified on this board. The exact DSI
PLL planner refuses the Innolux 56.9 MHz pixel clock because it cannot be
generated without rounding, and the `TCON_LCD1` planner refuses the LG panel's
1,280-line height because the controller path caps active height at 1,080 lines.
Both refusals enforce the documented hardware limits and make no claim about
physical panel compatibility.

## Host evidence and remaining physical work

The [EDID host check](../checks/display-edid.c) constructs a synthetic
256-block EDID containing 255 timings where only the final extension advertises
a timing accepted by the DisplayPort mode filter. It also checks generation
invalidation on hot-plug changes and rejection of truncated records or bad
checksums. Downloaded reference files, revisions, hashes and licenses are
recorded in [the display source manifest](display-class-sources.json), and
required third-party notices live in [the notice file](display-panel-MIT.txt).

The [TCON LCD host check](../checks/a733-tcon-lcd.py) exercises `TCON_LCD1`
timing and `DSI1` video planning on the host. No physical panel is attached to
qualify electrical signaling, panel commands, backlight control or visible
scanout.

## The HDMI service uses a separate admission path

Applications drive board displays through
[`include/sunstone_display_service.h`](../include/sunstone_display_service.h),
backed by the privileged owner in [`apps/os/display.c`](../apps/os/display.c).
When listing outputs or reading modes, the HDMI owner powers up the Video
Output 1 (`VO1`) blocks, reads the hot-plug detect signal and reads EDID over
Display Data Channel (`DDC`), then places `VO1` back in reset. It budgets 1 s
to start all EDID byte reads and 10 ms per byte for clock stretching. Any
short read fails with `-1`, records a `DDC` fault with the first unread byte
offset, and discards all discovered modes. The owner requires an HDMI vendor
block, filters timings to the supported 720p and 1080p CTA modes within the
sink's `max_tmds_hz`, and re-reads hot plug and EDID during
`ss_display_set_mode`. The owner checks hot plug before and after each flip.
A disconnect invalidates the mode and starts shutdown. A short unplug
between samples can escape detection. A failed flip can still leave the
engine reading the new frame. Keep every submitted frame unchanged until
`ss_display_off` succeeds. Select a mode again after reconnecting.

```c
struct ss_display_output outs[SS_DISPLAY_OUTPUTS];
struct sunstone_display_mode modes[8];
int n = ss_display_outputs(outs);
for (int i = 0; i < n; ++i) {
    if (outs[i].state != SS_DISPLAY_CONNECTED) continue;
    int m = ss_display_modes((unsigned)i, modes, 8);
    if (m > 0 && ss_display_set_mode((unsigned)i, &modes[0], SS_DISPLAY_XRGB8888) == 1) {
        /* pixels must come from ss_memory_acquire and remain immutable until ss_display_off. */
        (void)ss_display_show((unsigned)i, pixels, modes[0].width * 4u);
        (void)ss_display_off((unsigned)i);
    }
    break;
}
```

For `TYPEC24` (DisplayPort), the service checks negotiated hot-plug status
from the Type-C provider only when DisplayPort alternate mode is enabled,
reporting `SS_DISPLAY_DISCONNECTED` when hot plug is low and
`SS_DISPLAY_UNAVAILABLE` otherwise. See
[current output evidence](status/display-g2d.md#display-outputs).
