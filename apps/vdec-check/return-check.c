/* Submit each HEVC P after the first pair separately to reuse both slots. */
#include "return-check.h"
#include "sunstone_app.h"
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"

#ifdef SUNSTONE_VDEC_H264
#include "fixture.h"
#define JPEG_INPUT sizeof(vdec_check_fixture)
#define JPEG_PIXELS (VDEC_CHECK_FIXTURE_WIDTH * VDEC_CHECK_FIXTURE_HEIGHT * 3u / 2u)
#define CHECK_MAIN h264_decode_main
#define CHECK_INIT h264_decode_init
#define CODEC SS_VIDEO_DECODE_H264
#define FRAME_COUNT 3u
#define FRAME_CAPACITY (1920u * 1080u * 3u / 2u)
#else
#define JPEG_INPUT 0u
#define JPEG_PIXELS 0u
#define CHECK_MAIN hevc_decode_main
#define CHECK_INIT hevc_decode_init
#define CODEC SS_VIDEO_DECODE_HEVC
#define FRAME_COUNT 4u
#define FRAME_CAPACITY (2048u * 1080u * 3u / 2u)
#endif
#define REPORT_BYTES (sizeof(struct vdec_sequence_report) + JPEG_PIXELS + FRAME_COUNT * FRAME_CAPACITY)
const uint32_t ss_result_bytes = REPORT_BYTES;

void CHECK_INIT(void);
void CHECK_MAIN(void);
void CHECK_INIT(void)
{
    ss_main_task(2, 65536, SS_CORE(2));
}

void CHECK_MAIN(void)
{
    /* The stream, /input/stream, and the report the service fills: memory the decoder service reads and writes. */
    uint64_t stream_bytes;
    int directory = 0;
    void *in = NULL, *out = NULL;
    if (ss_file_stat("/input/stream", &stream_bytes, &directory) || directory ||
        !stream_bytes || stream_bytes > UINT32_MAX ||
        ss_memory_acquire(stream_bytes + JPEG_INPUT, SS_MEMORY_READ | SS_MEMORY_WRITE, &in) != SS_MEMORY_OK ||
        ss_memory_acquire(REPORT_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE, &out) != SS_MEMORY_OK)
        ss_fail(2);
    const int fd = ss_file_open("/input/stream", SS_FILE_READ);
    if (fd < 0 || ss_file_read(fd, 0, in, (size_t)stream_bytes) != (long)stream_bytes) ss_fail(2);
    if (ss_file_close(fd)) ss_fail(2);
    struct vdec_sequence_report *report = out;
    *report=(struct vdec_sequence_report){.magic=VDEC_SEQUENCE_MAGIC,.codec=CODEC};
    /* The clock owner reports ready before the device is opened. */
    const uint64_t ready_deadline = ss_counter_ticks() + UINT64_C(48000000);
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_counter_ticks()>=ready_deadline) ss_fail(3);
        ss_progress();
        vTaskDelay(1);
    }
    unsigned pictures = FRAME_COUNT;
    struct ss_video_decode_sequence job={
        .codec=CODEC,.input_base=(uintptr_t)in,.input_bytes=(uint32_t)stream_bytes,
        .output_base=(uintptr_t)out,.output_offset=sizeof(*report)
    };
#ifdef SUNSTONE_VDEC_HEVC
    /* The P start code offsets are relative to the Annex B stream. */
    uint32_t offsets[3];
    if (stream_bytes <= sizeof(offsets)) ss_fail(2);
    memcpy(offsets, in, sizeof(offsets));
    if (!offsets[0] || offsets[0] >= offsets[1] || offsets[1] >= offsets[2] ||
        offsets[2] >= stream_bytes - sizeof(offsets)) ss_fail(2);
    job.input_offset = sizeof(offsets);
    job.first_picture_bytes = offsets[0];
    job.input_bytes = offsets[1];
    pictures = 2;
#else
    /* Decode the JPEG into the report before reopening VE0 for H.264. */
    memcpy((uint8_t *)in + stream_bytes, vdec_check_fixture, JPEG_INPUT);
    const struct ss_video_decode_jpeg jpeg = {
        .input_base=(uintptr_t)in, .input_offset=stream_bytes, .input_bytes=JPEG_INPUT,
        .output_base=(uintptr_t)out, .output_offset=sizeof(*report), .output_bytes=JPEG_PIXELS
    };
    if (ss_video_decode_open_codec_until(SS_VIDEO_DECODE_JPEG, 0) != 1) ss_fail(4);
    struct ss_video_decode_done picture;
    int decoded = ss_video_decode_jpeg_result_until(&jpeg, &picture, ss_counter_ticks() / 24 + 250000);
    if (ss_video_decode_close() != 1) ss_fail(5);
    if (decoded != 1 || picture.output_bytes != JPEG_PIXELS) ss_fail(6);
    job.output_offset += JPEG_PIXELS;
#endif
    report->opened = ss_video_decode_open_codec_until(CODEC, 0);
    unsigned copied = 0;
    while (report->opened == 1) {
        job.output_bytes = pictures * FRAME_CAPACITY;
        struct ss_video_decode_sequence_done done;
        ss_progress();
        report->decoded = ss_video_decode_sequence_until(&job, &done, ss_counter_ticks() / 24 + 250000);
        if (report->decoded != 1) break;
        if (done.pictures != pictures || !done.picture_bytes || done.picture_bytes > FRAME_CAPACITY ||
            (copied && report->picture_bytes != done.picture_bytes)) {
            report->decoded = -2;
            break;
        }
        report->picture_bytes = done.picture_bytes;
        if (!copied) report->requested = done.requested;
        report->stray = done.stray;
        memcpy(report->frame + copied, done.frame, pictures * sizeof(done.frame[0]));
        ++report->sequences;
        copied += pictures;
        job.output_offset += pictures * done.picture_bytes;
        job.input_offset += job.input_bytes;
        if (copied == FRAME_COUNT) break;
#ifdef SUNSTONE_VDEC_HEVC
        job.input_bytes = copied == 2 ? offsets[2] - offsets[1] : (uint32_t)(stream_bytes - job.input_offset);
        job.first_picture_bytes = 0;
        pictures = 1;
#endif
    }
    report->closed = ss_video_decode_close();
    (void)ss_video_decode_fault(&report->fault,&report->fault_value);
    ss_finish(report, job.output_offset);
}
