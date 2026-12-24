# Display timing, connector and panel contracts

A display mode describes an exact pixel clock, active dimensions, front porches,
sync widths, back porches and sync polarity. It does not select a serializer,
framebuffer format, power supply or clock operating point. The refresh helper
returns the pixel clock divided by horizontal and vertical totals as an exact
rational rate. Interlaced modes retain their encoded field geometry and are
refused by the current native output profiles.

The public types and operations are in `include/sunstone_display.h`. HDMI,
DisplayPort, MIPI DSI and parallel LCD have distinct connector kinds. Parallel
panel descriptions can carry a bus width with zero serial lanes. No parallel
output route or native controller adapter is qualified.

## Discovered modes pass a separate hardware check

The Extended Display Identification Data (EDID) parser accepts complete digital
EDID 1.3 or 1.4 records. The 128-byte base block supplies the extension count.
EDID 1.4 can advertise up to 255 extension blocks when the record has no block
maps, for 256 blocks in total.
[VESA Enhanced EDID, Release A, revision 2, section 2.2 and table 3.1](https://cdck-file-uploads-global.s3.dualstack.us-west-2.amazonaws.com/nvidia/original/3X/b/b/bb5ea9561337ca1921f1380e85b1ab7d99b69483.pdf#page=21).

The parser checks the advertised length, each block checksum, Consumer Technology
Association (CTA) extension boundaries and the separate DisplayID checksum.
It visits base and CTA detailed timings, common integer-rate CTA video codes, and
DisplayID I/VII detailed timings in record order. Repeated advertised timings
also reach the visitor. The inventory reports skipped timing encodings and
unknown extensions. Standard and established timings require an additional
Display Monitor Timings table or timing formula.

Connector operations detect attachment, read complete EDID and validate modes.
Enumeration samples attachment before and after reading. The inventory borrows
the caller's EDID scratch buffer or the fixed panel's timing list. Keep the EDID
bytes unchanged while the inventory is in use. Visit its timings with
`sunstone_display_visit_modes` or select one with `sunstone_display_choose`.
Inventories bind to the connector and its local generation. A sampled disconnect or provider event change
invalidates an earlier inventory. Providers with interrupt hotplug events supply
an event generation. A polling provider can miss pulses entirely between
samples. The OS display service uses its own hot-plug and EDID handling.

An explicit mode request never selects a different timing as a fallback. Automatic
selection checks preferred modes first, then the remaining discovered timings.
Admission does not program a clock. The DisplayPort component checks the
requested timing as it reads every advertised block. HDMI and DisplayPort
accept 720p at 50 or 60 Hz and 1080p at 24, 25, 30, 50 or 60 Hz.
DisplayPort keeps the first two blocks for diagnostics.

DSI conversion takes explicit high-speed and low-speed clock rates and passes
the resulting timing through the PLL, packet and TCON checks. Unsupported
geometry, lanes, polarity, clock factors and transport features receive
explicit refusal results. The board routes four lanes from DSI1. Its timing
controller, TCON_LCD1, supports up to 1080p60 (A733 User Manual V1.00,
section 15.1.1).
No new clock or voltage operating point is selected.

## The selected panel remains separate from board wiring

A panel description holds timing modes, lanes or parallel bus width, pixel format,
transport flags, preparation commands, steps after video starts, shutdown commands
and named power, GPIO and backlight resources. The bounded sequence interface
executes one provider step per poll and retains a failure. Providers enforce the
absolute deadline, asynchronous command completion and minimum delays. The
interface does not infer voltages or physical pins from a model name.

The board description records the LCD connector as four-lane DSI1 with no fitted
panel. Native construction checks the panel identity and exact transport
timing against this description. Low-level callers without a board description
need external authorization. The OS display service reports LCD as unavailable
and has no provider to run the panel sequence.

Two public Linux descriptions exercise the panel interface: Innolux P079ZCA and
LG LH500WX1-SD03. Neither is a default or physically qualified accessory. The
current exact PLL planner refuses the Innolux 56.9 MHz mode; the LCD planner
refuses the LG panel's 1280-line height. These refusals preserve the existing
hardware limits and do not establish that either panel works on this board.

## Host evidence and remaining physical work

The [EDID host check](../checks/display-edid.c) uses a synthetic 256-block
EDID with 255 valid timings. Its final extension provides the only timing
accepted by the DisplayPort fixture. The check also validates
connector-generation invalidation and refusal of a short record or damaged
checksum. Downloaded reference files, revisions, hashes and licenses are listed
in [the display source manifest](display-class-sources.json). Required legal
notices are in [the notice file](display-panel-MIT.txt).

The [TCON LCD host check](../checks/a733-tcon-lcd.py) exercises LCD timing and
DSI video planning. The retired DSI image's fixture modeled the panel, PLL,
pins, PMIC, IOMMU and scanout path together. No panel is attached for physical
tests of the electrical interface, commands, backlight or visible pixels.

## The HDMI service uses a separate admission path

The application API in [sunstone_display_service.h](../include/sunstone_display_service.h)
uses the owner in [display.c](../apps/os/display.c). The owner passes each
advertised block to the common EDID parser. It allows one second to start
all byte reads and up to 10 ms for the last byte to finish. An incomplete
read returns `-1` with a DDC fault and the first unread byte offset.
The owner discards all modes on a read or parse failure.
It requires an HDMI vendor block and filters the advertised
timings by the [supported modes and link clock](os-device-services.md#display-outputs).
On mode set it samples hot plug and reads EDID again. A sampled disconnect
clears the timing cache and triggers shutdown. A reconnect requires a fresh
mode set. The service has no hot-plug interrupt.
[Current output evidence](status/display-g2d.md#display-outputs)
