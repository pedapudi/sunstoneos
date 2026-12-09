/* venc-check: the video encoder board check on the SunstoneOS interface (include/sunstone_video_encode.h,
 * docs/designs/video-encode.md) and its board record (apps/venc-check/record.h). It waits for the CPU clock owner to
 * finish the session grant's requests, opens the encoder (which powers PCK600 domain 3, cold-starts it with PLL_VE1 at
 * 624 MHz and reads its identity), generates the 640 by 480 NV12 picture of apps/venc-check/frame.h in the large region
 * "frame", encodes it with ss_video_encode_jpeg into the large region "jpeg", closes the encoder (also after a failed
 * open or encode) and returns the record, the answer and the JPEG file. apps/venc-check/host.py decodes the result.
 * Its session grants the video encoder (--device video-encode), lists the two large regions, "frame" then "jpeg", each
 * 2 MiB, read-write and unfilled (--large), a 5 s run deadline (--run-us) and a 262,144-byte result (--result-bytes). */
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_large.h"
#include "sunstone_video_encode.h"
#include "frame.h"
#include "record.h"
#include <string.h>

#define VE_CHECK_CLOCK_TICKS UINT64_C(48000000) /* 2 s at 24 MHz */
#define VE_CHECK_MAGIC UINT32_C(0x4b434556)     /* "VECK" */
#define VE_CHECK_JPEG_MAX 131072u               /* the largest file the result carries */
#define VE_CHECK_UNWRITTEN 0x5au
enum {VE_CHECK_ENCODED = 1, VE_CHECK_REFUSED = 2, VE_CHECK_CLOSE_FAILED = 3, VE_CHECK_ENCODE_FAILED = 4,
      VE_CHECK_NO_REGION = 5};
enum {VE_CHECK_REGION_FRAME = 0, VE_CHECK_REGION_JPEG = 1};    /* the session's large regions, in order */

void venc_check_main(const struct ss_grant *grant);
void venc_check_init(void);

/* The main task on core 2 with an 8 KiB stack. */
void venc_check_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}
struct video_encode_check_result {
    uint32_t magic, stage, status, open_result, close_result, fault_step, fault_value, encode_result;
    uint32_t clock_ready, frame_sum, frame_xor, jpeg_bytes;
    uint64_t clock[2], clock_ticks;
    /* Ticks of the application's own steps: the picture generated (before the encode) and the encode call's start to
     * its answer. */
    uint64_t generate_ticks, call_ticks;
    struct ss_video_encode_caps caps;
    struct ss_video_encode_done done;
    struct venc_check_record info;
    uint8_t jpeg[VE_CHECK_JPEG_MAX];
};
_Static_assert(sizeof(struct video_encode_check_result) <= 262144, "the result fits the session's 262,144-byte result size (--result-bytes)");

static struct ss_video_encode_jpeg job;
static int encode(void) { return ss_video_encode_jpeg(&job); }
static int finish_call(int (*call)(void))
{
    for (;;) {
        const int r = call();
        if (r) return r;
        if (ss_live() < 0) ss_fail(1);
        ss_progress();
        ss_video_encode_wait(100000);
    }
}
static void clock_words(uint64_t out[2])
{
    char line[192];
    unsigned long v[7] = {0};
    static const char *const keys[] = {"cpu_l_mhz=", "cpu_b_mhz=", "cpu_l_mv=", "cpu_b_mv=", "transitions=",
                                       "dsu_mhz=", "core="};
    if (ss_clock_info(line, sizeof(line)) > 0)
        for (unsigned i = 0; i < 7; ++i) {
            const char *at = strstr(line, keys[i]);
            if (!at) continue;
            unsigned long x = 0;
            for (at += strlen(keys[i]); *at >= '0' && *at <= '9'; ++at) x = x * 10 + (unsigned long)(*at - '0');
            v[i] = x;
        }
    out[0] = v[0] | v[1] << 16 | (uint64_t)v[6] << 32 | (uint64_t)v[4] << 40;
    out[1] = v[2] | v[3] << 16 | (uint64_t)v[5] << 32;
}
static uint8_t *region(unsigned index, size_t bytes)
{
    int ready;
    do { ss_progress(); ready = ss_large_wait(index, 100000); } while (ready == 0 && ss_live() >= 0);
    size_t capacity = 0;
    uint8_t *base = ready == 1 ? ss_large_base(index, &capacity) : NULL;
    return base && capacity >= bytes ? base : NULL;
}

void venc_check_main(const struct ss_grant *grant)
{
    (void)grant;
    static struct video_encode_check_result result;
    result.magic = VE_CHECK_MAGIC;
    result.stage = 1;
    const uint64_t began = ss_counter_ticks();
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_live() < 0 || ss_counter_ticks() - began > VE_CHECK_CLOCK_TICKS) break;
        ss_progress();
        vTaskDelay(1);
    }
    result.clock_ticks = ss_counter_ticks() - began;
    result.clock_ready = ss_clock_ready() == 1 && !ss_throttled();
    clock_words(result.clock);
    result.open_result = (uint32_t)finish_call(ss_video_encode_open);
    if ((int)result.open_result == 1) {
        (void)ss_video_encode_caps(&result.caps);
        uint8_t *frame = region(VE_CHECK_REGION_FRAME, VENC_CHECK_FRAME_BYTES);
        uint8_t *jpeg = region(VE_CHECK_REGION_JPEG, 1048576);
        if (frame && jpeg) {
            const uint64_t g = ss_counter_ticks();
            venc_check_fill(frame);
            result.generate_ticks = ss_counter_ticks() - g;
            for (uint32_t i = 0; i < VENC_CHECK_FRAME_BYTES; ++i) {
                result.frame_sum += frame[i];
                result.frame_xor ^= (uint32_t)frame[i] << ((i & 3u) * 8u);
            }
            memset(jpeg, VE_CHECK_UNWRITTEN, 1048576);
            job = (struct ss_video_encode_jpeg){VE_CHECK_REGION_FRAME, VE_CHECK_REGION_JPEG, 0, 0,
                VENC_CHECK_FRAME_BYTES, VE_CHECK_JPEG_MAX, SS_VIDEO_FORMAT_NV12, VENC_CHECK_WIDTH, VENC_CHECK_HEIGHT, 75};
            const uint64_t c = ss_counter_ticks();
            result.encode_result = (uint32_t)finish_call(encode);
            result.call_ticks = ss_counter_ticks() - c;
            (void)ss_video_encode_done(&result.done);
            result.jpeg_bytes = result.done.output_bytes;
            if ((int)result.encode_result == 1 && result.jpeg_bytes <= VE_CHECK_JPEG_MAX)
                memcpy(result.jpeg, jpeg, result.jpeg_bytes);
        }
        result.close_result = (uint32_t)finish_call(ss_video_encode_close);
        result.status = !frame || !jpeg ? VE_CHECK_NO_REGION :
            (int)result.encode_result != 1 ? VE_CHECK_ENCODE_FAILED :
            (int)result.close_result == 1 ? VE_CHECK_ENCODED : VE_CHECK_CLOSE_FAILED;
    } else {
        result.close_result = (uint32_t)finish_call(ss_video_encode_close);
        result.status = VE_CHECK_REFUSED;
    }
    (void)ss_video_encode_fault(&result.fault_step, &result.fault_value);
    (void)venc_check_record(&result.info);
    ss_finish(&result, sizeof(result));
}
