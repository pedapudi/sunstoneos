/* Submit one H.264 group (IDR, P, P) or the same HEVC sequence twice on one open.
 * /input/stream holds an Annex B H.264 group or the
 * little-endian first picture length followed by the HEVC stream.
 * Return the packed pictures in order for return-host.py to check. */
#include "return-check.h"
#include "sunstone_app.h"
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"

#ifdef SUNSTONE_VDEC_H264
#define CHECK_MAIN h264_decode_main
#define CHECK_INIT h264_decode_init
#define CODEC SS_VIDEO_DECODE_H264
#define PICTURES 3u
#define FRAME_CAPACITY (1920u * 1080u * 3u / 2u)
#define SEQUENCES 1u
#else
#define CHECK_MAIN hevc_decode_main
#define CHECK_INIT hevc_decode_init
#define CODEC SS_VIDEO_DECODE_HEVC
#define PICTURES 2u
#define FRAME_CAPACITY (2048u * 1080u * 3u / 2u)
#define SEQUENCES 2u
#endif
#define GROUP_BYTES (PICTURES * FRAME_CAPACITY)
#define REPORT_BYTES (sizeof(struct vdec_sequence_report) + SEQUENCES * GROUP_BYTES)
_Static_assert(PICTURES * SEQUENCES <= 4, "frame stamps fit in the report");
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
        !stream_bytes || stream_bytes > UINT32_MAX || ss_memory_acquire(stream_bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &in) != SS_MEMORY_OK ||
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
    unsigned pictures=PICTURES;
    struct ss_video_decode_sequence job={
        .codec=CODEC,.input_base=(uintptr_t)in,.input_bytes=(uint32_t)stream_bytes,
        .output_base=(uintptr_t)out,.output_offset=sizeof(*report)
    };
#ifdef SUNSTONE_VDEC_HEVC
    if(stream_bytes<=4)ss_fail(2);
    memcpy(&job.first_picture_bytes,in,4);
    job.input_offset=4;
    job.input_bytes-=4;
    if(job.first_picture_bytes==job.input_bytes)pictures=1;
#endif
    job.output_bytes=GROUP_BYTES;
    report->opened = ss_video_decode_open();
    for (unsigned i = 0; report->opened == 1 && i < SEQUENCES; ++i) {
        struct ss_video_decode_sequence_done done;
        ss_progress();
        report->decoded = ss_video_decode_sequence_until(&job, &done, ss_counter_ticks() / 24 + 250000);
        if (report->decoded != 1) break;
        if (done.pictures != pictures || !done.picture_bytes || done.picture_bytes > FRAME_CAPACITY ||
            (i && report->picture_bytes != done.picture_bytes)) {
            report->decoded = -2;
            break;
        }
        job.output_bytes = pictures * done.picture_bytes;
        report->picture_bytes = done.picture_bytes;
        if (!i) report->requested = done.requested;
        report->stray = done.stray;
        memcpy(report->frame + i * pictures, done.frame, pictures * sizeof(done.frame[0]));
        ++report->sequences;
        job.output_offset += job.output_bytes;
    }
    report->closed = ss_video_decode_close();
    (void)ss_video_decode_fault(&report->fault,&report->fault_value);
    ss_finish(report, job.output_offset);
}
