/* SPDX-License-Identifier: Apache-2.0 */
/* Use TinyUSB's Type I descriptor parser, asynchronous controls and capture
 * FIFO (MIT, sources.lock.json#tinyusb). The USB task owns all class calls. */
#include "uac.h"
#include "tusb.h"
#include "sunstone_app.h"

_Static_assert(USB_AUDIO_FRAMES * sizeof(int16_t) == CFG_TUH_AUDIO_STREAM_BUFSIZE, "capture FIFO size");

static struct {
    enum { IDLE, OPENING, STARTING, RUNNING, STOPPING, FAILED } state;
    uint8_t index, stream;
    unsigned unread;
    uint64_t ticks;
    bool configured, loss;
} mic;

/* A playback-only device can also have a feedback IN endpoint. */
void tuh_audio_mount_cb(uint8_t index)
{
    uint16_t vid, pid;
    if (!tuh_vid_pid_get(tuh_audio_get_dev_addr(index), &vid, &pid)) return;
    for (uint8_t s = 0; s < tuh_audio_stream_count(index); ++s)
        if (tuh_audio_stream_direction(index, s) == TUH_AUDIO_STREAM_CAPTURE) {
            os_usb_mic_mount(index, vid, pid);
            return;
        }
}

void usb_audio_lost(void) { mic.loss = true; }

/* SET_INTERFACE activates the microphone. Wait for bandwidth on first
 * open. A restart already owns the endpoint and needs no further wake. */
static void activate(void)
{
    int ready = usb_audio_ready();
    if (ready < 0) mic.state = IDLE; /* No alternate activated or transfer to drain. */
    if (ready > 0) mic.state = tuh_audio_start(mic.index, mic.stream) ? STARTING : FAILED;
}

int usb_audio_start(uint8_t index, uint32_t rate)
{
    if (mic.state != IDLE || !rate || !tuh_audio_mounted(index)) return -1;
    if (mic.configured && index != mic.index) return -1;
    for (uint8_t s = 0; s < tuh_audio_stream_count(index); ++s) {
        for (uint8_t i = 0; i < tuh_audio_config_count(index, s); ++i) {
            tuh_audio_stream_config_t c;
            if (!tuh_audio_config_get(index, s, i, &c) || c.dir != TUH_AUDIO_STREAM_CAPTURE ||
                c.format != TUH_AUDIO_FORMAT_S16_LE || c.channels != 1 || c.sample_rate != rate) continue;
            uint8_t active = tuh_audio_active_config(index, s);
            if (active == TUSB_INDEX_INVALID_8) {
                if (!tuh_audio_configure(index, s, i)) return -1;
            } else if (active != i) return -1;
            mic.configured = true;
            mic.index = index;
            mic.stream = s;
            mic.unread = 0;
            mic.loss = false;
            mic.state = OPENING;
            activate();
            return mic.state == OPENING || mic.state == STARTING ? 1 : -1;
        }
    }
    return -1;
}

void tuh_audio_event_cb(uint8_t index, uint8_t stream, tuh_audio_event_t event, tusb_xfer_result_t result)
{
    if (index != mic.index || stream != mic.stream || mic.state == IDLE) return;
    if (result != XFER_RESULT_SUCCESS || event == TUH_AUDIO_EVENT_XFER_FAILED) mic.state = FAILED;
    else if (event == TUH_AUDIO_EVENT_START_COMPLETE && mic.state == STARTING) mic.state = RUNNING;
    else if (event == TUH_AUDIO_EVENT_STOP_COMPLETE && mic.state == STOPPING) mic.state = IDLE;
}

void tuh_audio_umount_cb(uint8_t index)
{
    if (index == mic.index) {
        mic.configured = false;
        mic.state = IDLE;
    }
    os_usb_mic_unmount(index);
}

void tuh_audio_capture_cb(uint8_t index, uint8_t stream, uint16_t bytes)
{
    if (mic.state != RUNNING || index != mic.index || stream != mic.stream || mic.loss) return;
    /* TinyUSB truncates partial frames and overwrites old frames when full.
     * Neither may appear to the reader as a continuous recording. */
    if (bytes) mic.ticks = ss_counter_ticks();
    mic.unread += bytes / sizeof(int16_t);
    if (bytes % sizeof(int16_t) || mic.unread > USB_AUDIO_FRAMES) {
        mic.unread = 0;
        mic.loss = true;
    }
}

int usb_audio_read(int16_t samples[USB_AUDIO_FRAMES], uint64_t *ticks)
{
    if (!samples || !ticks) return -1;
    if (mic.state == OPENING) activate();
    if (mic.state == OPENING || mic.state == STARTING) return 0;
    if (mic.state != RUNNING) return -1;
    /* A missed interval leaves the preceding complete packets intact. */
    if (!mic.unread) return mic.loss ? USB_AUDIO_LOST : 0;
    unsigned n = tuh_audio_read(mic.index, mic.stream, samples, mic.unread);
    if (n != mic.unread) return USB_AUDIO_LOST;
    mic.unread = 0;
    *ticks = mic.ticks;
    return (int)n;
}

int usb_audio_stop(void)
{
    if (mic.state == OPENING) mic.state = IDLE;
    if (mic.state == IDLE) return 1;
    if (mic.state == FAILED) return -1;
    if (mic.state == RUNNING) {
        int drained = usb_audio_drain();
        if (drained != 1) return drained;
        if (tuh_audio_stop(mic.index, mic.stream)) mic.state = STOPPING;
    }
    return 0;
}
