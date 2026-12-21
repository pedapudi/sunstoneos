/* Copy frames of an attached UVC webcam, and its list of modes, and return them to the host in the application result.
 *
 * The application chooses the stream's mode first (ss_usb_camera_select): the one /input/mode names, if the run gives
 * that file (a line "FORMAT WIDTH HEIGHT FPS": FORMAT MJPEG, YUYV or 0, and 0 for any field means any), else the
 * camera's largest mode. The first camera call starts the USB host; until a camera attaches every call answers
 * SS_USB_NO_DEVICE, and the application keeps asking. If no frame comes within FIRST_US of its start, or within NEXT_US
 * of the last frame it copied, it finishes with what it has: the frames copied so far, or none with the mode count (or
 * the negative answer of ss_usb_camera_modes) and the chosen mode. Without that bound a stream that stops early leaves
 * the run's limit to discard everything, the evidence of how far the camera got included. The result is assembled on the heap, sized from the stream's negotiated dwMaxVideoFrameSize (each
 * frame's max_bytes), and ss_finish copies it into the result record the runner reads back. The first frame the camera
 * completes is copied at once; later frames are taken one second apart, so the camera's automatic exposure has time to
 * settle in a dim room. Between copies every completed frame is released at once, so each copied frame is the newest
 * one. Frames are packed back to back until the next one would not fit, or FRAMES are copied. A stop after the first
 * frame finishes with the frames copied so far; a camera that refuses the mode finishes with its modes and no frames.
 *
 * The result starts with six little-endian 64-bit words: the frame count, the frame bytes, the camera's mode count (negative: ss_usb_camera_modes's answer when no mode was listed), the
 * negotiated dwMaxVideoFrameSize, the chosen mode's format << 32 | fps and its width << 32 | height. Then per frame slot
 * four words: its sequence number, its byte count, its format (SS_USB_FRAME_*) and the width in the upper and the
 * height in the lower 32 bits of the last word. Then MODES slots of struct ss_usb_camera_mode (four 32-bit words,
 * largest first), then the frames back to back. tools/uvc-frames.py turns the result into images and lists the modes.
 *
 * Failures: 2 the camera disconnected, 3 a frame's slices disagree with its size, 4 a
 * release refused, 5 the negotiated frame is larger than the result, 6 the selection was refused, 7 no heap. */
#include "sunstone_app.h"
#include "control.h"

#include <stdlib.h>
#include <string.h>

void usb_webcam_main(void);
void usb_webcam_init(void);

/* FIRST_US: the run that captured the first frames (entry 1797263931740738906-f156f33a) had its result within 127 s
 * of launch, image load and USB bring-up included; 100 s from the application's start leaves the runner's 180 s limit
 * room to read the result back. NEXT_US: frames come at 5 to 30 per second, so 10 s without one means the stream has
 * stopped. */
enum { FRAMES = 4, MODES = 64, SPACING_US = 1000000, WAIT_US = 20000 };
#define FIRST_US UINT64_C(100000000)
#define NEXT_US UINT64_C(10000000)
enum { HEADER = (6 + 4 * FRAMES) * sizeof(uint64_t), LIST = MODES * sizeof(struct ss_usb_camera_mode) };
/* Frame room: four 1920x1080 frames at two bytes a pixel (4,147,200 bytes each), the uncompressed size USB 2.0 webcams
 * commonly report as their 1080p modes' dwMaxVideoFrameSize. A larger negotiated frame gets fewer copies; one larger
 * than all of it fails 5. */
enum { FRAME_ROOM = 4 * 1920 * 1080 * 2 };
_Static_assert(HEADER + LIST + FRAME_ROOM >= USB_WEBCAM_CONTROL_BYTES, "shared result capacity");
const uint32_t ss_result_bytes = HEADER + LIST + FRAME_ROOM;

void usb_webcam_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
}

static uint64_t now_us(void) { return ss_counter_ticks() / 24; }
static unsigned copied, seen;
static uint64_t *result;

static _Noreturn void fail(uint32_t detail) { ss_fail_value(detail, copied | (seen < 0xffff ? seen : 0xffff) << 16); }

/* The mode /input/mode names, or all zero (the largest) without that file. */
static struct ss_usb_camera_mode wanted(void)
{
    struct ss_usb_camera_mode want = {0};
    const int fd = ss_file_open("/input/mode", SS_FILE_READ);
    if (fd < 0) return want;
    char text[64] = {0};
    const long n = ss_file_read(fd, 0, text, sizeof(text) - 1);
    ss_file_close(fd);
    if (n <= 0) return want;
    char *p = text;
    if (!strncmp(p, "MJPEG", 5)) { want.format = SS_USB_FRAME_MJPEG; p += 5; }
    else if (!strncmp(p, "YUYV", 4)) { want.format = SS_USB_FRAME_YUYV; p += 4; }
    want.width = (uint32_t)strtoul(p, &p, 10);
    want.height = (uint32_t)strtoul(p, &p, 10);
    want.fps_max = (uint32_t)strtoul(p, &p, 10);
    return want;
}

/* The camera's modes and the chosen one into the header and list, once the camera is identified. */
static void record_modes(const struct ss_usb_camera_mode *want)
{
    struct ss_usb_camera_mode *list = (struct ss_usb_camera_mode *)(void *)((uint8_t *)result + HEADER);
    result[2] = (uint64_t)(int64_t)ss_usb_camera_modes(list, MODES);
    struct ss_usb_camera_mode chosen;
    if (ss_usb_camera_select(want, &chosen) == 1) {
        result[4] = (uint64_t)chosen.format << 32 | chosen.fps_max;
        result[5] = (uint64_t)chosen.width << 32 | chosen.height;
    }
}

/* The next completed frame; frames before not_before_us are released unread. 0 when none comes by give_up, -1 when
 * the camera answers -1 (the mode refused, or the camera gone) or the host has failed. */
static uint64_t give_up;
static int next_frame(struct ss_usb_camera_frame *frame, uint64_t not_before_us)
{
    for (;;) {
        const int r = ss_usb_camera_acquire(frame);
        if (r == -1 || r == SS_USB_HOST_FAILED) return -1;
        if (r == 1) {
            ++seen;
            if (now_us() >= not_before_us) return 1;
            if (ss_usb_camera_release(frame->token) != 1) fail(4);
            continue;
        }
        if (now_us() >= give_up) return 0;
        ss_progress();
        ss_usb_wait(WAIT_US);
    }
}

void usb_webcam_main(void)
{
    usb_webcam_control_if_requested();
    const struct ss_usb_camera_mode want = wanted();
    struct ss_usb_camera_mode chosen;
    if (ss_usb_camera_select(&want, &chosen) != 1) fail(6);
    result = calloc(1, HEADER + LIST);
    if (!result) fail(7);
    give_up = now_us() + FIRST_US;
    uint8_t *out = NULL;
    size_t capacity = 0, used = 0;
    uint64_t not_before = 0;
    while (copied < FRAMES) {
        struct ss_usb_camera_frame frame;
        const int got = next_frame(&frame, not_before);
        if (got < 0) {
            if (copied) fail(2);
            record_modes(&want);
            ss_finish(result, HEADER + LIST);
        }
        if (!got) break;
        not_before = now_us() + SPACING_US;
        if (!out) {
            record_modes(&want);
            const size_t largest = frame.max_bytes > frame.bytes ? frame.max_bytes : frame.bytes;
            if (largest > FRAME_ROOM) fail(5);
            result[3] = frame.max_bytes;
            capacity = largest <= FRAME_ROOM / FRAMES ? FRAMES * largest : FRAME_ROOM;
            uint64_t *grown = realloc(result, HEADER + LIST + capacity);
            if (!grown) fail(7);
            result = grown;
            out = (uint8_t *)result + HEADER + LIST;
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
        give_up = now_us() + NEXT_US;
        uint64_t *record = &result[6 + 4 * copied];
        record[0] = frame.sequence;
        record[1] = bytes;
        record[2] = frame.format;
        record[3] = (uint64_t)frame.width << 32 | frame.height;
        used += bytes;
        ++copied;
    }
    if (!copied) {
        record_modes(&want);
        ss_finish(result, HEADER + LIST);
    }
    result[0] = copied;
    result[1] = used;
    ss_finish(result, HEADER + LIST + used);
}
