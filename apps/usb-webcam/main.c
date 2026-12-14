/* Copy frames of an attached UVC webcam and return them to the host in the application result.
 *
 * The session grants the camera and one output region, which holds the result while it is assembled; ss_finish then
 * copies it into the result record the runner reads back, so the session's result size must cover it. The first frame
 * the camera completes is copied at once; later frames are taken one second apart, so the camera's automatic exposure
 * has time to settle in a dim room. Between copies every completed frame is released at once, so each copied frame is
 * the newest one. Frames are packed back to back until the next one would not fit, or FRAMES are copied.
 *
 * The result starts with two words, the frame count and the frame bytes, then per frame four words: its sequence
 * number, its byte count, its format (SS_USB_FRAME_*) and the width in the upper and the height in the lower 32 bits of
 * the last word. The frames follow. tools/uvc-frames.py turns the result into images. The OS selects the format (VGA YUYV when the
 * camera offers it, docs/designs/usb-host-classes.md). The normal return then drains and halts the controller and stops
 * the Type-C source (the registered return path, docs/status/usb.md). */
#include "sunstone_app.h"

#include <string.h>

void usb_webcam_main(const struct ss_grant *grant);
void usb_webcam_init(void);

enum { FRAMES = 4, SPACING_US = 1000000 };

void usb_webcam_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}

/* The next completed frame; frames before not_before_us are released unread. */
static void next_frame(struct ss_usb_camera_frame *frame, uint64_t not_before_us)
{
    for (;;) {
        const int r = ss_usb_camera_acquire(frame);
        if (r < 0) ss_fail(2);
        if (r == 1) {
            if (ss_counter_ticks() / 24 >= not_before_us) return;
            if (ss_usb_camera_release(frame->token) != 1) ss_fail(4);
            continue;
        }
        ss_progress();
        ss_usb_wait(20000);
    }
}

void usb_webcam_main(const struct ss_grant *grant)
{
    if (grant->devices != SS_DEVICE_USB_CAMERA || grant->region_count != 1) ss_fail(1);
    uint64_t *result = grant->regions[0].base;
    const size_t header = (2 + 4 * FRAMES) * sizeof(uint64_t);
    if (grant->regions[0].bytes < header) ss_fail(1);
    uint8_t *out = (uint8_t *)result + header;
    const size_t capacity = grant->regions[0].bytes - header;
    memset(result, 0, header);
    size_t used = 0;
    uint64_t not_before = 0;
    unsigned count = 0;
    while (count < FRAMES) {
        struct ss_usb_camera_frame frame;
        next_frame(&frame, not_before);
        not_before = ss_counter_ticks() / 24 + SPACING_US;
        if (frame.bytes > capacity - used) {
            ss_usb_camera_release(frame.token);
            break;
        }
        size_t bytes = 0;
        for (size_t i = 0; i < frame.slice_count; ++i) {
            const struct ss_usb_frame_slice *slice = &frame.slices[i];
            if (slice->bytes > frame.bytes - bytes) ss_fail(3);
            memcpy(out + used + bytes, slice->data, slice->bytes);
            bytes += slice->bytes;
            ss_progress();
        }
        if (bytes != frame.bytes) ss_fail(3);
        if (ss_usb_camera_release(frame.token) != 1) ss_fail(4);
        uint64_t *record = &result[2 + 4 * count];
        record[0] = frame.sequence;
        record[1] = bytes;
        record[2] = frame.format;
        record[3] = (uint64_t)frame.width << 32 | frame.height;
        used += bytes;
        ++count;
    }
    if (!count) ss_fail(5);
    result[0] = count;
    result[1] = used;
    ss_finish(result, header + used);
}
