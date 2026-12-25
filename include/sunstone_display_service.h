#ifndef SUNSTONE_DISPLAY_SERVICE_H
#define SUNSTONE_DISPLAY_SERVICE_H
/* The display outputs (docs/os-device-services.md#display): the board's display connectors, driven by the display
 * engine (DE) through a timing controller. An application lists the outputs, reads the modes a connected output can
 * show, sets one with a pixel format, and then shows frames it fills in memory it took with ss_memory_acquire: each
 * show is a page flip that takes effect at a vertical blank and returns when the display latches the new frame.
 * The service checks HDMI hot plug when listing outputs or reading modes. It also checks before and after each flip.
 * A detected disconnect invalidates the mode and triggers shutdown. After reconnecting, set a mode again.
 * A disconnect between samples can be missed.
 * During HDMI playback, flips remain available and off and mode changes
 * return -1. Stop playback before shutdown, including after a disconnect.
 *
 * Every call blocks its task until the OS has done the register work and returns 1 done (or a count) or -1 on failure.
 * The mode and EDID types are in sunstone_display.h. */
#include <stdint.h>
#include "sunstone_display.h"
#ifdef __cplusplus
extern "C" {
#endif

#define SS_DISPLAY_OUTPUTS 3u
enum ss_display_state {
    SS_DISPLAY_DISCONNECTED, /* nothing attached (no hot-plug signal) */
    SS_DISPLAY_CONNECTED,    /* a sink is attached; its modes can be read */
    SS_DISPLAY_UNAVAILABLE   /* the OS cannot drive this output (ss_display_info says why) */
};
/* fault_detail on an unavailable DSI or DisplayPort connector. A timing
 * plan or an asserted hot-plug signal alone cannot authorize scanout. */
enum ss_display_blocker {
    SS_DISPLAY_PANEL_MISSING=1, SS_DISPLAY_PANEL_TIMING, SS_DISPLAY_PANEL_SEQUENCE,
    SS_DISPLAY_DP_DISABLED, SS_DISPLAY_DP_NO_STATUS, SS_DISPLAY_DP_HPD_LOW, SS_DISPLAY_DP_LINK
};
enum ss_display_format { SS_DISPLAY_XRGB8888 = 1, SS_DISPLAY_RGB565 = 2 };
struct ss_display_output {
    char name[16];                             /* the board's connector name */
    enum sunstone_display_connector connector;
    uint32_t state;                            /* enum ss_display_state */
    uint32_t on;                               /* 1 while a mode is set */
};
/* The board's outputs, index order; returns their number. */
int ss_display_outputs(struct ss_display_output out[SS_DISPLAY_OUTPUTS]);
/* HDMI modes from the connected sink's EDID, or a configured DSI panel's
 * timings that fit the host and timing controller. Check output state before
 * setting a mode. Copies up to capacity and returns the total count.
 * The preferred mode carries SUNSTONE_MODE_PREFERRED. Returns -1 if none can be read. */
int ss_display_modes(unsigned output, struct sunstone_display_mode *modes, unsigned capacity);
/* Set one of those modes with a pixel format and start the output, showing black until the first frame.
 * While HDMI is active, a timing absent from its mode list is refused without blanking the connected
 * output. If a monitor swap went undetected, call ss_display_off before reading the new modes. */
int ss_display_set_mode(unsigned output, const struct sunstone_display_mode *mode, uint32_t format);
/* Show the frame at pixels (in memory from ss_memory_acquire, readable; rows of stride bytes, a multiple of 4) from
 * the next vertical blank. The service can show frames from up to four distinct allocations per mode set. Repeated
 * flips within those allocations use the existing mappings. A flip can fail after the engine loads the frame.
 * Keep every submitted frame immutable until ss_display_off succeeds, even if ss_display_show returns -1.
 * The OS holds every mapped allocation until the display engine resets and detaches from the IOMMU. */
int ss_display_show(unsigned output, const void *pixels, uint32_t stride);
/* Stop the output, return its clocks and leases, and hold its blocks in reset. */
int ss_display_off(unsigned output);
/* What the output runs and its first failure (fault 0 none; steps in apps/os/display.c). pixel_hz is the rate the
 * PLL produces from the board's oscillator, which can differ from the mode's nominal rate; flip_us is the last show's
 * time from its submission to the display latching it, and vblanks counts vertical blanks while on. */
struct ss_display_info {
    uint32_t fault, fault_detail;
    uint32_t pixel_hz, format;
    uint32_t edid_bytes, edid_modes, edid_hdmi;
    uint32_t flips, flip_us, vblanks, underflows;
    uint32_t edid_lpcm48_stereo; /* HDMI sink advertises 48 kHz stereo 16-bit PCM */
};
int ss_display_info(unsigned output, struct ss_display_info *);

#ifdef __cplusplus
}
#endif
#endif
