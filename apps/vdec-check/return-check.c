/* The OS decoder's finite H.264 and HEVC check (SUNSTONE_APPLICATION h264-decode or hevc-decode, cmake/a733-os.cmake):
 * it decodes the two-picture fixture of the file /input/stream and returns the report with both pictures' pixels, which
 * apps/vdec-check/return-host.py decodes. The stream is the H.264 fixture as it is (input.h264 of the h264-interframes
 * evidence), or for HEVC the first picture's byte count as a little-endian 32-bit word followed by the two-picture
 * HEVC stream (two-pictures.hevc of the hevc-decode evidence; checks/os-vdec-sequence.py fixture() builds the same).
 * Pass it to the runner as --input stream=PATH. */
#include "return-check.h"
#include "sunstone_app.h"
#include "sunstone_video_decode.h"
#include "FreeRTOS.h"
#include "task.h"

static int finish_call(int (*fn)(void))
{
    for (;;) {
        const int result = fn();
        if (result) return result;
        if (ss_stop_requested()) ss_fail(1);
        ss_progress();
        ss_video_decode_wait(100000);
    }
}

#if SUNSTONE_VDEC_CODEC == 264
#include "a733_video_h264.h"
#define CHECK_MAIN h264_decode_main
#define CHECK_INIT h264_decode_init
#define PICTURE_BYTES A733_H264_OUTPUT_BYTES
#else
#include "a733_video_hevc.h"
#define CHECK_MAIN hevc_decode_main
#define CHECK_INIT hevc_decode_init
#define PICTURE_BYTES A733_HEVC_PICTURE_BYTES
#endif
/* The report and the packed pixels of the fixture's two pictures (return-host.py), which the service writes behind it. */
#define PICTURES 2u
#define REPORT_BYTES (sizeof(struct vdec_sequence_report) + PICTURES * (size_t)PICTURE_BYTES)
const uint32_t ss_result_bytes = REPORT_BYTES;

void CHECK_INIT(void);
void CHECK_MAIN(void);
void CHECK_INIT(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

static const void *stream;
static uint64_t stream_bytes;
static struct vdec_sequence_report *report;
static int decode_sequence(void) { return vdec_check_sequence(stream, (size_t)stream_bytes, report, REPORT_BYTES); }

void CHECK_MAIN(void)
{
    /* The stream, /input/stream, and the report the service fills: memory the decoder service reads and writes. */
    int directory = 0;
    void *in = NULL, *out = NULL;
    if (ss_storage_files(1, 512) < 0 || ss_file_stat("/input/stream", &stream_bytes, &directory) || directory ||
        !stream_bytes || ss_memory_acquire(stream_bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &in) != SS_MEMORY_OK ||
        ss_memory_acquire(REPORT_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE, &out) != SS_MEMORY_OK)
        ss_fail(2);
    const int fd = ss_file_open("/input/stream", SS_FILE_READ);
    if (fd < 0 || ss_file_read(fd, 0, in, (size_t)stream_bytes) != (long)stream_bytes) ss_fail(2);
    (void)ss_file_close(fd);
    stream = in;
    report = out;
    *report=(struct vdec_sequence_report){.magic=VDEC_SEQUENCE_MAGIC,.codec=SUNSTONE_VDEC_CODEC};
    /* The clock owner reports ready before the device is opened. */
    const uint64_t ready_deadline = ss_counter_ticks() + UINT64_C(48000000);
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_stop_requested() || ss_counter_ticks()>=ready_deadline) ss_fail(3);
        ss_progress();
        vTaskDelay(1);
    }
    report->opened = finish_call(ss_video_decode_open);
    report->decoded = report->opened == 1 ? finish_call(decode_sequence) : -1;
    report->closed = finish_call(ss_video_decode_close);
    (void)ss_video_decode_fault(&report->fault,&report->fault_value);
    const uint64_t bytes = sizeof(*report) + (uint64_t)report->pictures * report->picture_bytes;
    if (bytes > REPORT_BYTES) ss_fail(4);
    ss_finish(report,(size_t)bytes);
}
