/* Checksum the first frame of an attached UVC webcam in place, release its USB slices and finish.
 *
 * The result is four words: the frame's sequence number, its byte count, the FNV-1a checksum of its bytes and the
 * width in the upper and the height in the lower 32 bits of the last word. The OS selects the format (VGA YUYV when the
 * camera offers it, docs/designs/usb-host-classes.md). The normal return then drains and halts the controller and stops
 * the Type-C source (the registered return path, docs/status/usb.md). */
#include "sunstone_app.h"

void usb_webcam_main(const struct ss_grant *grant);
void usb_webcam_init(void);

void usb_webcam_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}
void usb_webcam_main(const struct ss_grant *grant)
{
    if (grant->devices != SS_DEVICE_USB_CAMERA || grant->region_count) ss_fail(1);
    struct ss_usb_camera_frame frame;
    for (;;) {
        const int r = ss_usb_camera_acquire(&frame);
        if (r < 0) ss_fail(2);
        if (r == 1) break;
        ss_progress();
        ss_usb_wait(20000);
    }
    uint32_t checksum = 2166136261u;
    size_t bytes = 0;
    for (size_t i = 0; i < frame.slice_count; ++i) {
        const struct ss_usb_frame_slice *slice = &frame.slices[i];
        for (size_t n = 0; n < slice->bytes; ++n) checksum = (checksum ^ slice->data[n]) * 16777619u;
        bytes += slice->bytes;
        ss_progress();
    }
    if (bytes != frame.bytes) ss_fail(3);
    if (ss_usb_camera_release(frame.token) != 1) ss_fail(4);
    const uint64_t result[4] = {frame.sequence, bytes, checksum, (uint64_t)frame.width << 32 | frame.height};
    ss_finish(result, sizeof(result));
}
