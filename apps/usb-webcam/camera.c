#include "control.h"
#include "sunstone_usb_camera.h"
#include "sunstone_video_decode.h"

#include <string.h>

/* Keep individual owner waits below the one-second progress window.
 * This is a fault bound. A 30 fps stream has only 33.3 ms per frame. */
#define DECODE_WAIT_US 250000u
#define CAMERA_TIMEOUT_US UINT64_C(100000000)
enum { CAMERA_WAIT_US = 20000, CAMERA_NOT_READY = -4, CAMERA_RELEASE_FAILED = -5,
       CAMERA_MEMORY_FAILED = -6, CAMERA_OPEN_FAILED = -7, CAMERA_DECODE_FAILED = -8,
       CAMERA_OUTPUT_FAILED = -9, CAMERA_FRAME_FAILED = -10 };

static int prime_camera(void)
{
    const struct ss_usb_camera_mode mode = {SS_USB_FRAME_MJPEG, CONTROL_WIDTH, CONTROL_HEIGHT, 30};
    struct ss_usb_camera_mode chosen;
    if (ss_usb_camera_select(&mode, &chosen) != 1) return -1;
    const uint64_t until = ss_counter_ticks() / COUNTER_PER_US + CAMERA_TIMEOUT_US;
    while (ss_counter_ticks() / COUNTER_PER_US < until) {
        struct ss_usb_camera_frame frame;
        const int got = ss_usb_camera_acquire(&frame);
        if (got == 1) return ss_usb_camera_release(frame.token) == 1 ? 1 : CAMERA_RELEASE_FAILED;
        if (got == -1 || got == SS_USB_HOST_FAILED) return got;
        ss_progress();
        ss_usb_wait(CAMERA_WAIT_US);
    }
    return CAMERA_NOT_READY;
}

void *usb_webcam_camera_open(struct control_result *result)
{
    result->camera_status = prime_camera();
    if (result->camera_status != 1 || result->magic != DECODE_MAGIC) return NULL;
    struct decode_report *report = (void *)(result + 1);
    void *work = NULL;
    /* The decoder's private mappings handle DMA. Both ranges here have
     * only CPU readers and writers and remain live across every call. */
    report->allocated = ss_memory_acquire(CONTROL_JPEG_BYTES + CONTROL_PIXEL_BYTES,
        SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY, &work);
    if (report->allocated != SS_MEMORY_OK) {
        result->camera_status = CAMERA_MEMORY_FAILED;
        return NULL;
    }
    ss_progress();
    report->opened = ss_video_decode_open_until(ss_counter_ticks() / COUNTER_PER_US + DECODE_WAIT_US);
    if (report->opened != 1) result->camera_status = CAMERA_OPEN_FAILED;
    return work;
}

void usb_webcam_decoder_close(struct control_result *result, void *work)
{
    struct decode_report *report = (void *)(result + 1);
    ss_progress();
    (void)ss_video_decode_fault(&report->fault_step, &report->fault_value);
    /* An open can fail after the first hardware write and still need close. */
    report->closed = ss_video_decode_close();
    uint8_t *jpeg = (void *)(report + 1);
    if (report->pixel_bytes) jpeg += CONTROL_LUMA_BYTES;
    memcpy(jpeg, work, result->jpeg_bytes);
    memcpy(jpeg + result->jpeg_bytes, (uint8_t *)work + CONTROL_JPEG_BYTES, report->pixel_bytes);
    report->freed = ss_memory_release(work);
}

static int gather(const struct ss_usb_camera_frame *frame, uint8_t *destination)
{
    if (frame->format != SS_USB_FRAME_MJPEG || frame->width != CONTROL_WIDTH || frame->height != CONTROL_HEIGHT ||
        frame->bytes < 4) return 0;
    if (destination) {
        if (!ss_usb_camera_copy(frame, destination, CONTROL_JPEG_BYTES)) return 0;
        return destination[0] == 0xff && destination[1] == 0xd8;
    }
    /* Keep the first JPEG. The USB service checks slice lengths before
     * publication, so later frames need only a marker check across slices. */
    const struct ss_usb_frame_slice *s = frame->slices;
    if (frame->bytes > CONTROL_JPEG_BYTES || !s || !frame->slice_count || !s->data || !s->bytes ||
        s->data[0] != 0xff) return 0;
    if (s->bytes > 1) return s->data[1] == 0xd8;
    return frame->slice_count > 1 && s[1].bytes && s[1].data && s[1].data[0] == 0xd8;
}

/* Average nonoverlapping 8 by 8 blocks of the packed 1920 by 1080 Y plane.
 * Accumulate absolute changes before replacing the previous reduced plane.
 * Even a black to white transition sums to only 32,400 * 255. */
static unsigned reduce_luma(const struct ss_video_yu12 *view, uint8_t *plane, int previous)
{
    const uint8_t *y = (const uint8_t *)(uintptr_t)view->base + view->offset;
    unsigned change = 0;
    for (unsigned row = 0; row < view->height; row += 8) {
        for (unsigned col = 0; col < view->width; col += 8) {
            unsigned sum = 0;
            for (unsigned i = 0; i < 8; ++i) {
                const uint8_t *line = y + (row + i) * view->width + col;
                for (unsigned j = 0; j < 8; ++j) sum += line[j];
            }
            const unsigned value = (sum + 32) / 64;
            if (previous) change += value > *plane ? value - *plane : *plane - value;
            *plane++ = (uint8_t)value;
        }
    }
    return change;
}

static int decode(struct control_result *result, void *work, struct decode_frame *frame)
{
    const struct ss_video_decode_jpeg job = {
        .input_base = (uintptr_t)work, .output_base = (uintptr_t)work,
        .input_bytes = result->jpeg_bytes, .output_offset = CONTROL_JPEG_BYTES,
        .output_bytes = CONTROL_PIXEL_BYTES,
    };
    struct ss_video_decode_done done;
    const int status = ss_video_decode_jpeg_result_until(&job, &done,
        frame->released / COUNTER_PER_US + DECODE_WAIT_US);
    frame->returned = ss_counter_ticks();
    if (status != 1) return CAMERA_DECODE_FAILED;
    struct ss_video_yu12 view;
    if (!ss_video_decode_jpeg_view(&job, &done, &view) ||
        view.width != CONTROL_WIDTH || view.height != CONTROL_HEIGHT ||
        done.trigger_ticks < frame->released ||
        done.irq_ticks < done.trigger_ticks || done.done_ticks < done.irq_ticks ||
        done.done_ticks > frame->returned) return CAMERA_OUTPUT_FAILED;

    frame->trigger = done.trigger_ticks;
    frame->irq = done.irq_ticks;
    frame->published = done.done_ticks;
    struct decode_report *report = (void *)(result + 1);
    frame->luma_sad = reduce_luma(&view, (void *)(report + 1), report->decoded != 0);
    frame->ready = ss_counter_ticks();
    report->pixel_bytes = done.output_bytes;
    ++report->decoded;
    return 1;
}

static struct decode_frame *record_frame(struct control_result *result, void *work,
                                         const struct ss_usb_camera_frame *frame, uint64_t end)
{
    const uint64_t acquired = ss_counter_ticks();
    if (acquired < result->phase[1].began || acquired >= end) return NULL;
    if (result->frames == CONTROL_MAX_FRAMES) {
        ++result->extra_frames;
        return NULL;
    }

    const unsigned index = result->frames++;
    struct decode_frame *timing = NULL;
    uint8_t *destination = result->jpeg_bytes ? NULL : (void *)(result + 1);
    if (work) {
        struct decode_report *report = (void *)(result + 1);
        timing = &report->frame[index];
        timing->completed_us = frame->completed_us;
        timing->no_slot_drops = frame->no_slot_drops;
        /* A partial gather or a refused job invalidates the old pair. */
        result->jpeg_bytes = report->pixel_bytes = 0;
        destination = work;
    }
    const int valid = gather(frame, destination);
    result->frame[index] = (struct control_frame){acquired, frame->sequence, (uint32_t)frame->bytes, valid};
    if (valid && destination) result->jpeg_bytes = (uint32_t)frame->bytes;
    if (timing) timing->gathered = ss_counter_ticks();
    return timing;
}

void usb_webcam_camera_phase(struct control_result *result, void *work, uint64_t end)
{
    while (ss_counter_ticks() < end) {
        struct ss_usb_camera_frame frame;
        const int got = ss_usb_camera_acquire(&frame);
        if (got == 1) {
            struct decode_frame *timing = record_frame(result, work, &frame, end);
            if (ss_usb_camera_release(frame.token) != 1) {
                result->camera_status = CAMERA_RELEASE_FAILED;
                break;
            }
            if (timing) {
                timing->released = ss_counter_ticks();
                result->camera_status = result->jpeg_bytes ? decode(result, work, timing) : CAMERA_FRAME_FAILED;
                if (result->camera_status != 1) break;
            }
        } else if (got < 0) {
            result->camera_status = got;
            break;
        } else {
            ss_usb_wait(CAMERA_WAIT_US);
        }
        ss_progress();
    }
}
