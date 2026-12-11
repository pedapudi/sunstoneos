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
an event generation. The HDMI adapter samples HPD and reports no interrupt event
source; pulses entirely between samples remain undetectable. Existing HDMI service
still controls output stop and retained ownership after disconnect. A sampled
disconnect permanently invalidates the owner's cached EDID. A new sink requires
a new admitted owner; reconnect cannot publish an earlier sink's modes.

An explicit mode request never selects a different timing as a fallback. Automatic
selection checks preferred modes first, then the remaining discovered timings.
Admission does not program a clock. The HDMI constructor accepts generic pixel
timing and derives the exact hardware profile key used by the frozen session ABI.
The TV timing controller consumes that pixel timing. HDMI admits its existing
exact 720p60 and 1080p60 analog profiles; an already prepared owner admits only its authenticated
profile. DisplayPort admits its existing 720p60 profile by visiting timings as it
reads each advertised block. Its copied result retains up to two blocks for
diagnostics.

The DE planner consumes generic pixel timing and either XRGB8888 or RGB565 geometry.
The existing LCD and TV entry points delegate their surface geometry to that
planner. DSI conversion takes explicit HS/LS rates and passes the resulting timing
through the existing PLL, packet and TCON checks. Unsupported geometry, lanes,
polarity, clock factors and transport features receive explicit refusal results.
No new clock or voltage operating point is selected.

## The selected panel remains separate from board wiring

A panel description holds timing modes, lanes or parallel bus width, pixel format,
transport flags, preparation commands, steps after video starts, shutdown commands
and named power, GPIO and backlight resources. The bounded sequence interface
executes one provider step per poll and retains a failure. Providers enforce the
absolute deadline, asynchronous command completion and minimum delays. The
interface does not infer voltages or physical pins from a model name.

The board description records the LCD connector as four-lane DSI1 with no fitted
panel. The DSI application copies that route and adds its authenticated session's
selected panel, exact mode and preparation/enable steps before acquiring supplies.
Native construction checks the panel identity and exact transport timing against
this description. The existing session callback executes panel commands under the
same retained resource ownership. Low-level callers without a board description
retain their existing external authorization requirement.

Two public Linux descriptions exercise the panel interface: Innolux P079ZCA and
LG LH500WX1-SD03. Neither is a default or physically qualified accessory. The
current exact PLL planner refuses the Innolux 56.9 MHz mode; the LCD planner
refuses the LG panel's 1280-line height. These refusals preserve the existing
hardware limits and do not establish that either panel works on this board.

## Host evidence and remaining physical work

The [EDID host check](../checks/display-edid.c) uses a synthetic 256-block
EDID with 255 valid timings. Its final extension provides the only timing
accepted by the HDMI and DisplayPort profiles. The check also validates
connector-generation invalidation and refusal of a short record or damaged
checksum. Downloaded reference files, revisions, hashes and licenses are listed
in [the display source manifest](display-class-sources.json). Required legal
notices are in [the notice file](display-panel-MIT.txt).

The existing scanout and native ownership checks cover the composed retained DMA
path. The DSI application fixture exercises supported authenticated 720p and 1080p
sessions through board-route selection, panel description, actual native provider,
PLL, pins, PMIC, IOMMU and scanout code with modeled hardware. Host success does
not establish electrical compatibility, visible pixels, interrupt hotplug delivery,
backlight operation or fault recovery. No panel is attached for physical tests.
