/* Follow an attached UVC webcam across an unplug and a replug, and return the timeline in the application result.
 *
 * The application takes every completed frame and releases it at once, and records each change of what
 * ss_usb_camera_acquire answers: frames (1, or 0 while the next frame is not complete), SS_USB_NO_DEVICE (-2),
 * a refusal (-1) or SS_USB_HOST_FAILED (-3). It finishes when it has seen frames, then the camera absent, then
 * AFTER frames again; or at DEADLINE_US from its start, with what it has.
 *
 * The result is little-endian: eight 64-bit words (event count, frames in all, frames with a slice sum that disagrees
 * with the frame's size, releases refused, the outcome: 1 the cycle completed, 0 the deadline came first; then the
 * frame width << 32 | height, format and bytes of the last frame), then EVENTS slots of six 64-bit words: the time in
 * microseconds since the application started, the new answer (as a signed value), the frames taken since the
 * previous event, the first and last frame sequence numbers of that span and its last frame's byte count. */
#include "sunstone_app.h"

void usb_webcam_hotplug_main(void);
void usb_webcam_hotplug_init(void);

/* DEADLINE_US: the first frames came within 127 s of launch in the earlier webcam runs; the person unplugging needs a
 * minute or two after that; the runner limit of this run is set above it. AFTER: about 2 to 6 seconds of frames at
 * 5 to 30 frames a second, enough to show the stream is back and steady. */
#define DEADLINE_US UINT64_C(420000000)
enum { EVENTS = 64, AFTER = 60, WAIT_US = 20000 };
enum { HEADER = 8, SLOT = 6 };
const uint32_t ss_result_bytes = (HEADER + SLOT * EVENTS) * sizeof(uint64_t);
static uint64_t result[HEADER + SLOT * EVENTS];

void usb_webcam_hotplug_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
}

static uint64_t now_us(void) { return ss_counter_ticks() / 24; }

void usb_webcam_hotplug_main(void)
{
    const uint64_t start = now_us();
    int state = 99;                 /* no answer yet */
    uint64_t span = 0, first_seq = 0, last_seq = 0, last_bytes = 0;
    unsigned phase = 0;             /* 0 no frames yet, 1 frames seen, 2 camera gone after frames, 3 frames again */
    uint64_t again = 0;
    while (now_us() - start < DEADLINE_US) {
        struct ss_usb_camera_frame frame;
        const int r = ss_usb_camera_acquire(&frame);
        const int now_state = r == 0 ? 1 : r;
        if (now_state != state) {
            const uint64_t n = result[0];
            if (n < EVENTS) {
                uint64_t *e = &result[HEADER + SLOT * n];
                e[0] = now_us() - start; e[1] = (uint64_t)(int64_t)now_state; e[2] = span;
                e[3] = first_seq; e[4] = last_seq; e[5] = last_bytes;
                result[0] = n + 1;
            }
            state = now_state;
            span = 0;
            if (state != 1 && phase == 1) phase = 2;
        }
        if (r == 1) {
            size_t sum = 0;
            for (size_t i = 0; i < frame.slice_count; ++i) sum += frame.slices[i].bytes;
            if (sum != frame.bytes) ++result[2];
            if (!span) first_seq = frame.sequence;
            last_seq = frame.sequence;
            last_bytes = frame.bytes;
            ++span;
            ++result[1];
            result[5] = (uint64_t)frame.width << 32 | frame.height;
            result[6] = frame.format;
            result[7] = frame.bytes;
            if (ss_usb_camera_release(frame.token) != 1) ++result[3];
            if (phase == 0) phase = 1;
            if (phase == 2) { phase = 3; again = 0; }
            if (phase == 3 && ++again >= AFTER) {
                result[4] = 1;
                break;
            }
            continue;
        }
        ss_progress();
        ss_usb_wait(WAIT_US);
    }
    /* The open span as a last event, so the frames after the final change are counted. */
    if (result[0] < EVENTS) {
        uint64_t *e = &result[HEADER + SLOT * result[0]];
        e[0] = now_us() - start; e[1] = (uint64_t)(int64_t)100; e[2] = span;
        e[3] = first_seq; e[4] = last_seq; e[5] = last_bytes;
        ++result[0];
    }
    ss_finish(result, sizeof(result));
}
