/* Copy frames of an attached UVC webcam, and its mode catalog, and return them to the host in the application result.
 *
 * The application asks for a mode first (USB_WEBCAM_FORMAT, USB_WEBCAM_WIDTH, USB_WEBCAM_HEIGHT; all 0, the default,
 * ask for the camera's largest picture in any format), and the OS picks it from the camera's catalog and negotiates it
 * (ss_usb_camera_request). The first camera call starts the USB host; until a camera attaches every call answers
 * SS_USB_NO_DEVICE, and the application keeps asking: it has no time bound of its own and waits until it has its
 * frames or the OS stops. The result is assembled on the heap, sized from the negotiated dwMaxVideoFrameSize, and
 * ss_finish copies it into the result record the runner reads back. The first frame the camera completes is copied at
 * once; later frames are taken one second apart, so the camera's automatic exposure has time to settle in a dim room.
 * Between copies every completed frame is released at once, so each copied frame is the newest one. Frames are packed
 * back to back until the next one would not fit, or FRAMES are copied. A stop after the first frame finishes with the
 * frames copied so far. A refused mode (not in the catalog, or too large for the host's retained pages) finishes with
 * the catalog and no frames.
 *
 * The result starts with four words: the frame count, the frame bytes, the catalog bytes (sizeof(struct
 * ss_usb_camera_catalog), or 0 when the camera never published it) and 1 when the mode was refused. Then per frame slot
 * four words: its sequence number, its byte count, its format (SS_USB_FRAME_*) and the width in the upper and the
 * height in the lower 32 bits of the last word. Then the catalog, then the frames back to back. tools/uvc-frames.py
 * turns the result into images and prints the catalog.
 *
 * Failures: 1 the OS stopped before a frame, 2 the camera refused or disconnected before publishing its catalog, 3 a
 * frame's slices disagree with its size, 4 a release refused, 5 the negotiated frame is larger than the result, 6 the
 * request was refused, 7 no heap for the result. */
#include "sunstone_app.h"

#include <stdlib.h>
#include <string.h>

void usb_webcam_main(void);
void usb_webcam_init(void);

#ifndef USB_WEBCAM_FORMAT
#define USB_WEBCAM_FORMAT 0
#define USB_WEBCAM_WIDTH 0
#define USB_WEBCAM_HEIGHT 0
#endif
enum { FRAMES = 4, SPACING_US = 1000000, WAIT_US = 20000 };
enum { HEADER = (4 + 4 * FRAMES) * sizeof(uint64_t), CATALOG = sizeof(struct ss_usb_camera_catalog) };
/* Frame room: four 1920x1080 YUYV frames (4,147,200 bytes each), the largest uncompressed picture a USB 2.0 webcam
 * commonly offers; a larger negotiated frame gets fewer copies, and one larger than all of it fails 5. */
enum { FRAME_ROOM = 4 * 1920 * 1080 * 2 };
const uint32_t ss_result_bytes = HEADER + CATALOG + FRAME_ROOM;

void usb_webcam_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}

static uint64_t now_us(void) { return ss_counter_ticks() / 24; }
static unsigned copied, seen;
static uint64_t *result;

/* A failure names the step in its detail and carries the frames copied and seen; ss_fail_value adds the USB host's
 * state, the camera's stage among it (apps/os/client.c os_usb_host_snapshot). */
static _Noreturn void fail(uint32_t detail) { ss_fail_value(detail, copied | (seen < 0xffff ? seen : 0xffff) << 16); }

/* The catalog into the result, once the OS has it; 1 when copied. */
static int catalog(void)
{
    struct ss_usb_camera_catalog *c = (struct ss_usb_camera_catalog *)(void *)((uint8_t *)result + HEADER);
    for (;;) {
        const int r = ss_usb_camera_catalog(c);
        if (r == 1) { result[2] = CATALOG; result[3] = c->refused; return 1; }
        if (r != 0 || ss_stop_requested()) return 0;
        ss_usb_wait(WAIT_US); /* 0: a read overlapped the owner's update. */
    }
}

/* The next completed frame; frames before not_before_us are released unread. 0 when the OS stops first, -1 when the
 * camera answers -1 (refused or gone). */
static int next_frame(struct ss_usb_camera_frame *frame, uint64_t not_before_us)
{
    for (;;) {
        const int r = ss_usb_camera_acquire(frame);
        if (r == -1) return -1;
        if (r == 1) {
            ++seen;
            if (now_us() >= not_before_us) return 1;
            if (ss_usb_camera_release(frame->token) != 1) fail(4);
            continue;
        }
        if (ss_stop_requested()) return 0;
        ss_progress();
        ss_usb_wait(WAIT_US);
    }
}

void usb_webcam_main(void)
{
    if (ss_usb_camera_request(USB_WEBCAM_FORMAT, USB_WEBCAM_WIDTH, USB_WEBCAM_HEIGHT) != 1) fail(6);
    result = calloc(1, HEADER + CATALOG);
    if (!result) fail(7);
    uint8_t *out = NULL;
    size_t capacity = 0, used = 0;
    uint64_t not_before = 0;
    while (copied < FRAMES) {
        struct ss_usb_camera_frame frame;
        const int got = next_frame(&frame, not_before);
        if (got < 0) {
            if (copied || !catalog()) fail(2);
            ss_finish(result, HEADER + CATALOG);
        }
        if (!got) break;
        not_before = now_us() + SPACING_US;
        if (!out) {
            /* The catalog holds the negotiation by the time a frame completes; room for FRAMES frames of the
             * negotiated maximum, within the result record. */
            if (!catalog()) fail(2);
            const struct ss_usb_camera_catalog *c = (const void *)((uint8_t *)result + HEADER);
            const size_t largest = c->max_video_frame > frame.bytes ? c->max_video_frame : frame.bytes;
            if (largest > FRAME_ROOM) fail(5);
            capacity = largest <= FRAME_ROOM / FRAMES ? FRAMES * largest : FRAME_ROOM;
            uint64_t *grown = realloc(result, HEADER + CATALOG + capacity);
            if (!grown) fail(7);
            result = grown;
            out = (uint8_t *)result + HEADER + CATALOG;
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
        uint64_t *record = &result[4 + 4 * copied];
        record[0] = frame.sequence;
        record[1] = bytes;
        record[2] = frame.format;
        record[3] = (uint64_t)frame.width << 32 | frame.height;
        used += bytes;
        ++copied;
    }
    if (!copied) fail(1);
    result[0] = copied;
    result[1] = used;
    ss_finish(result, HEADER + CATALOG + used);
}
