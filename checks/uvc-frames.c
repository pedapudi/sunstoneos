/* Run the webcam's production camera window. The USB model invalidates
 * slices on release. The decoder model parses the gathered JPEG and
 * publishes distinct output per job to catch stale pixels on failures. */
#include "control.h"
#include "sunstone_app.h"
#include "sunstone_video_decode.h"
#include "a733_video_jpeg.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *scenario;
static int is(const char *name) { return !strcmp(scenario, name); }
static uint64_t now, end;
static unsigned acquired, held, jobs, opens, closes, releases;
static uint8_t input[CONTROL_JPEG_BYTES], slices[CONTROL_JPEG_BYTES];
static size_t length;
static void *memory;

uint64_t ss_counter_ticks(void) { return now += COUNTER_PER_US; }
void ss_progress(void) {}
void ss_usb_wait(uint32_t us) { assert(us); now = end; }

int ss_usb_camera_select(const struct ss_usb_camera_mode *want, struct ss_usb_camera_mode *chosen)
{
    assert(want->format == SS_USB_FRAME_MJPEG && want->width == 1920 && want->height == 1080 && want->fps_max == 30);
    *chosen = *want;
    return 1;
}

int ss_usb_camera_acquire(struct ss_usb_camera_frame *frame)
{
    assert(!held);
    if (acquired == 3) return is("disconnect") ? SS_USB_NO_DEVICE : 0;
    held = ++acquired;
    memcpy(slices, input, length);
    static struct sunstone_camera_span parts[2];
    parts[0] = (struct sunstone_camera_span){slices, 1};
    parts[1] = (struct sunstone_camera_span){slices + 1, length - 1};
    *frame = (struct ss_usb_camera_frame){
        .token = held, .generation = 1, .sequence = held, .slices = parts, .slice_count = 2, .bytes = length,
        .width = 1920, .height = 1080, .format = SS_USB_FRAME_MJPEG, .max_bytes = CONTROL_JPEG_BYTES,
        .completed_us = now / COUNTER_PER_US, .no_slot_drops = 3
    };
    if (held == 3) {
        if (is("bad-slice")) parts[1].bytes = SIZE_MAX;
        if (is("short-slice")) --parts[1].bytes;
        if (is("bad-shape")) frame->height = 720;
        if (is("oversize")) frame->bytes = CONTROL_JPEG_BYTES + 1;
        if (is("late")) now = end;
        if (is("untimed")) frame->completed_us = 0;
        if (is("future")) frame->completed_us += 100;
        if (is("regression")) frame->completed_us = 1;
        if (is("drop-reset")) frame->no_slot_drops = 0;
        if (is("backlog")) {
            now += 110000 * COUNTER_PER_US;
            frame->completed_us = now / COUNTER_PER_US - 40000;
            ++frame->no_slot_drops;
        }
    }
    return 1;
}

int ss_usb_camera_release(uint64_t token)
{
    assert(held && token == held);
    held = 0;
    memset(slices, 0, length);
    now += 2 * COUNTER_PER_US;
    ++releases;
    return token == 3 && is("release") ? -1 : 1;
}

int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{
    assert(!memory && !held && bytes == CONTROL_JPEG_BYTES + CONTROL_PIXEL_BYTES);
    assert(access == (SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_CPU_ONLY));
    if (is("allocate")) return SS_MEMORY_NO_SPACE;
    *base = memory = malloc(bytes);
    assert(memory);
    return SS_MEMORY_OK;
}

int ss_memory_release(void *base)
{
    assert(memory && memory == base && closes == 1);
    free(memory);
    memory = NULL;
    return SS_MEMORY_OK;
}

int ss_video_decode_open_until(uint64_t deadline)
{
    assert(memory && deadline > now / COUNTER_PER_US && !opens);
    ++opens;
    return is("open") ? -1 : 1;
}

int ss_video_decode_jpeg_until(const struct ss_video_decode_jpeg *job, struct ss_video_decode_done *out,
                                      uint64_t deadline)
{
    assert(!held && opens == 1 && !closes && deadline > now / COUNTER_PER_US);
    assert(job->input_base == (uintptr_t)memory && job->output_base == job->input_base);
    assert(!job->input_offset && job->input_bytes == length && !memcmp(input, memory, length));
    assert(job->output_offset == CONTROL_JPEG_BYTES && job->output_bytes == CONTROL_PIXEL_BYTES);
    struct a733_video_jpeg picture;
    assert(a733_video_jpeg_parse(memory, length, &picture));
    struct a733_video_jpeg_tables tables;
    assert(a733_video_jpeg_prepare(&picture, &tables));
    ++jobs;
    memset((uint8_t *)memory + job->output_offset, jobs == 1 ? 128 : 2, job->output_bytes);
    if (jobs == 2 && is("decode")) return -1;
    if (jobs == 2) {
        uint8_t *y = (uint8_t *)memory + job->output_offset;
        for (unsigned row = 0; row < 1080; ++row)
            for (unsigned col = 0; col < 1920; ++col)
                *y++ = (uint8_t)((row / 8 + col / 8) % 234 + col % 8 + 2 * (row % 8));
    }
    struct ss_video_decode_done done = {
        .magic = SS_VIDEO_DECODE_DONE_MAGIC, .bytes = sizeof(done),
        .width = picture.width, .height = picture.height, .output_bytes = job->output_bytes,
        .trigger_ticks = now + 24, .irq_ticks = now + 72, .done_ticks = now + 120
    };
    now = done.done_ticks + 24 * 1000;
    if (jobs == 2 && is("wrong-size")) --done.output_bytes;
    if (jobs == 2 && is("stale")) done.trigger_ticks = 1;
    *out = done;
    return 1;
}

int ss_video_decode_fault(uint32_t *step, uint32_t *value)
{
    if (!is("decode")) return 0;
    *step = 17;
    *value = 42;
    return 1;
}

int ss_video_decode_close(void)
{
    assert(!held && memory && opens == 1 && !closes);
    ++closes;
    return is("close") ? -1 : 1;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    scenario = argv[1];
    length = fread(input, 1, sizeof(input), stdin);
    assert(length > 4);
    struct control_result *result = calloc(1, USB_WEBCAM_CONTROL_BYTES);
    assert(result);
    result->magic = is("camera") ? CONTROL_MAGIC : DECODE_MAGIC;
    result->camera_requested = 1;
    result->adc_open = result->gpio_open = result->adc_close = result->gpio_close = 1;
    const uint64_t period = CONTROL_PERIOD_US * COUNTER_PER_US;
    result->phase[0].began = period;
    result->phase[0].sample[0] = (struct control_sample){1, 2, 3, 0, 0, CONTROL_OK};
    void *work = usb_webcam_camera_open(result);
    if (result->camera_status == 1) {
        now = result->phase[1].began = (CONTROL_PERIODS + 2) * period;
        result->phase[1].sample[0] = (struct control_sample){1, 2, 3 * COUNTER_PER_US, 0, 0, CONTROL_OK};
        end = now + CONTROL_PERIODS * period;
        usb_webcam_camera_phase(result, work, end);
    }
    if (work) usb_webcam_decoder_close(result, work);
    assert(!memory && !held && acquired == releases && opens == closes);
    assert(opens == (unsigned)(!is("camera") && !is("allocate")));
    assert(acquired == ((is("allocate") || is("open")) ? 1u : 3u));
    if (is("release") || is("bad-shape") || is("bad-slice") || is("short-slice") || is("oversize") || is("late"))
        assert(jobs == 1);
    if (!opens || is("open")) assert(!jobs);
    size_t bytes = sizeof(*result) + result->jpeg_bytes;
    if (!is("camera")) {
        const struct decode_report *report = (const void *)(result + 1);
        bytes += sizeof(*report) + report->pixel_bytes;
        if (report->pixel_bytes) bytes += CONTROL_LUMA_BYTES;
    }
    assert(fwrite(result, 1, bytes, stdout) == bytes);
    free(result);
}
