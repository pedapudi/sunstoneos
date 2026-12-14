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
#define CHECK_MAIN h264_decode_main
#define CHECK_INIT h264_decode_init
#else
#define CHECK_MAIN hevc_decode_main
#define CHECK_INIT hevc_decode_init
#endif

void CHECK_INIT(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

void CHECK_MAIN(const struct ss_grant *grant)
{
    if (grant->region_count != 2 || grant->regions[1].bytes < sizeof(struct vdec_sequence_report))
        ss_fail(2);
    struct vdec_sequence_report *report = grant->regions[1].base;
    *report=(struct vdec_sequence_report){.magic=VDEC_SEQUENCE_MAGIC,.codec=SUNSTONE_VDEC_CODEC};
    /* The clock owner reports ready before the device is opened. */
    const uint64_t ready_deadline = ss_counter_ticks() + UINT64_C(48000000);
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_stop_requested() || ss_counter_ticks()>=ready_deadline) ss_fail(3);
        ss_progress();
        vTaskDelay(1);
    }
    report->opened = finish_call(ss_video_decode_open);
    report->decoded = report->opened == 1 ? finish_call(vdec_check_sequence) : -1;
    report->closed = finish_call(ss_video_decode_close);
    (void)ss_video_decode_fault(&report->fault,&report->fault_value);
    const uint64_t bytes = sizeof(*report) + (uint64_t)report->pictures * report->picture_bytes;
    if (bytes > grant->regions[1].bytes) ss_fail(4);
    ss_finish(report,(size_t)bytes);
}
