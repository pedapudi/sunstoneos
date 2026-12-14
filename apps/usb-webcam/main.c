/* Copy frames of an attached UVC webcam and return them to the host in the application result.
 *
 * The session grants the camera. The result is assembled on the heap, sized from the first frame, and ss_finish copies
 * it into the result record the runner reads back, so the session's result size must cover it. The first frame
 * the camera completes is copied at once; later frames are taken one second apart, so the camera's automatic exposure
 * has time to settle in a dim room. Between copies every completed frame is released at once, so each copied frame is
 * the newest one. Frames are packed back to back until the next one would not fit, or FRAMES are copied.
 *
 * The result starts with two words, the frame count and the frame bytes, then per frame four words: its sequence
 * number, its byte count, its format (SS_USB_FRAME_*) and the width in the upper and the height in the lower 32 bits of
 * the last word. The frames follow. tools/uvc-frames.py turns the result into images. The OS selects the format (VGA YUYV when the
 * camera offers it, docs/designs/usb-host-classes.md). The normal return then drains and halts the controller and stops
 * the Type-C source (the registered return path, docs/status/usb.md).
 *
 * Failures: 2 the camera refused or disconnected, 3 a frame's slices disagree with its size, 4 a release refused, 5 the
 * first frame is too large, 6 no frame before the run's finish, 7 no heap for the result. */
#include "sunstone_app.h"

#include <stdlib.h>
#include <string.h>

void usb_webcam_main(const struct ss_grant *grant);
void usb_webcam_init(void);

/* MARGIN_US: a frame wait ends this long before the run's finish, so the application's own failure, with the host's
 * state, is recorded before the OS ends the run; it covers one 20 ms ss_usb_wait and the call into the OS. */
enum { FRAMES = 4, SPACING_US = 1000000, WAIT_US = 20000, MARGIN_US = 100000 };

void usb_webcam_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}

static uint64_t now_us(void) { return ss_counter_ticks() / 24; }
static uint64_t give_up_us;
static unsigned copied, seen;

/* A failure names the step in its detail and carries the frames copied and seen; ss_fail_value adds the USB host's
 * state, the camera's stage among it (apps/os/client.c os_usb_host_snapshot). */
static _Noreturn void fail(uint32_t detail) { ss_fail_value(detail, copied | (seen < 0xffff ? seen : 0xffff) << 16); }

/* The next completed frame; frames before not_before_us are released unread. */
static void next_frame(struct ss_usb_camera_frame *frame, uint64_t not_before_us)
{
    for (;;) {
        const int r = ss_usb_camera_acquire(frame);
        if (r < 0) fail(2);
        if (r == 1) {
            ++seen;
            if (now_us() >= not_before_us) return;
            if (ss_usb_camera_release(frame->token) != 1) fail(4);
            continue;
        }
        if (now_us() >= give_up_us) fail(6);
        ss_progress();
        ss_usb_wait(WAIT_US);
    }
}

void usb_webcam_main(const struct ss_grant *grant)
{
    if (grant->devices != SS_DEVICE_USB_CAMERA || grant->region_count || grant->finish_by_us <= MARGIN_US) ss_fail(1);
    give_up_us = grant->finish_by_us - MARGIN_US;
    const size_t header = (2 + 4 * FRAMES) * sizeof(uint64_t);
    uint64_t *result = NULL;
    uint8_t *out = NULL;
    size_t capacity = 0, used = 0;
    uint64_t not_before = 0;
    while (copied < FRAMES) {
        struct ss_usb_camera_frame frame;
        next_frame(&frame, not_before);
        not_before = now_us() + SPACING_US;
        if (!result) {
            /* Room for FRAMES frames of the first one's size: YUYV frames all have it; a larger MJPEG frame ends the
             * sequence below. */
            if (frame.bytes > (SIZE_MAX - header) / FRAMES) fail(5);
            capacity = FRAMES * frame.bytes;
            result = calloc(1, header + capacity);
            if (!result) fail(7);
            out = (uint8_t *)result + header;
        }
        if (frame.bytes > capacity - used) {
            ss_usb_camera_release(frame.token);
            break;
        }
        size_t bytes = 0;
        for (size_t i = 0; i < frame.slice_count; ++i) {
            const struct ss_usb_frame_slice *slice = &frame.slices[i];
            if (slice->bytes > frame.bytes - bytes) fail(3);
            memcpy(out + used + bytes, slice->data, slice->bytes);
            bytes += slice->bytes;
            ss_progress();
        }
        if (bytes != frame.bytes) fail(3);
        if (ss_usb_camera_release(frame.token) != 1) fail(4);
        uint64_t *record = &result[2 + 4 * copied];
        record[0] = frame.sequence;
        record[1] = bytes;
        record[2] = frame.format;
        record[3] = (uint64_t)frame.width << 32 | frame.height;
        used += bytes;
        ++copied;
    }
    if (!copied) fail(5);
    result[0] = copied;
    result[1] = used;
    ss_finish(result, header + used);
}
