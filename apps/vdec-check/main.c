/* Decode a fixed JPEG stream and return the first frame's register record
 * with the request and engine timings for each verified frame. */
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_large.h"
#include "sunstone_video_decode.h"
#include "fixture.h"
#include "record.h"
#include <string.h>

void vdec_check_main(const struct ss_grant *grant);
void vdec_check_init(void);
#define VDEC_CHECK_LARGE_JPEG 0u
#define VDEC_CHECK_LARGE_PIXELS 1u

/* The bound on the clock owner's requests: its three transitions take well under a second (docs/os-image-history.md,
 * the recognizer's one-second bound), inside its 5 s run deadline (--run-us). */
#define VD_CHECK_CLOCK_TICKS UINT64_C(48000000) /* 2 s at 24 MHz */

#define VD_CHECK_MAGIC UINT32_C(0x4b434456) /* "VDCK" */
/* The fixture's active YU12 bytes: the Y plane, then Cb and Cr at half the width and height. */
#define VD_CHECK_PIXELS (VDEC_CHECK_FIXTURE_WIDTH * VDEC_CHECK_FIXTURE_HEIGHT + \
    2u * ((VDEC_CHECK_FIXTURE_WIDTH + 1u) / 2u) * ((VDEC_CHECK_FIXTURE_HEIGHT + 1u) / 2u))
/* The output region's bytes before the decode, so that a byte the service did not write shows. */
#define VD_CHECK_UNWRITTEN 0x5au
#define VD_CHECK_FRAMES 64u
enum {VD_CHECK_DECODED = 1, VD_CHECK_REFUSED = 2, VD_CHECK_CLOSE_FAILED = 3, VD_CHECK_DECODE_FAILED = 4,
      VD_CHECK_NO_REGION = 5};
struct video_decode_check_result {
    uint32_t magic, stage, status, open_result, close_result, fault_step, fault_value, decode_result;
    /* clock_ready: 1 when the clock owner had finished and the thermal policy was not throttling before the open, 0
     * when the bound passed first. clock: the parsed ss_clock_info line, packed as cpu_l_mhz | cpu_b_mhz << 16 |
     * core << 32 | transitions << 40, then cpu_l_mv | cpu_b_mv << 16 | dsu_mhz << 32. clock_ticks: the wait. */
    uint32_t clock_ready, frames;
    uint64_t clock[2], clock_ticks;
    struct ss_video_decode_done done;
    struct vdec_check_record info;
    uint8_t pixels[VD_CHECK_PIXELS];
    struct {uint32_t request_ticks, engine_ticks;} timing[VD_CHECK_FRAMES];
};
_Static_assert(sizeof(struct video_decode_check_result) <= 12288, "the result fits the --result-bytes of its session");

static struct ss_video_decode_jpeg job;
static int decode(void) { return ss_video_decode_jpeg(&job); }
static int finish_call(int (*call)(void))
{
    for (;;) {
        const int r = call();
        if (r) return r;
        if (ss_live() < 0) ss_fail(1);
        ss_progress();
        ss_video_decode_wait(100000);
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

void vdec_check_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}
void vdec_check_main(const struct ss_grant *grant)
{
    (void)grant;
    static struct video_decode_check_result result;
    result.magic = VD_CHECK_MAGIC;
    result.stage = 3;
    static struct vdec_check_record first;
    unsigned recorded_first = 0;
    const uint64_t began = ss_counter_ticks();
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_live() < 0 || ss_counter_ticks() - began > VD_CHECK_CLOCK_TICKS) break;
        ss_progress();
        vTaskDelay(1);
    }
    result.clock_ticks = ss_counter_ticks() - began;
    result.clock_ready = ss_clock_ready() == 1 && !ss_throttled();
    clock_words(result.clock);
    result.open_result = (uint32_t)finish_call(ss_video_decode_open);
    if ((int)result.open_result == 1) {
        /* The regions have no source: the loader marks them ready after the application starts. */
        uint8_t *input = region(VDEC_CHECK_LARGE_JPEG, VDEC_CHECK_FIXTURE_BYTES);
        uint8_t *output = region(VDEC_CHECK_LARGE_PIXELS, VD_CHECK_PIXELS);
        if (input && output) {
            memcpy(input, vdec_check_fixture, VDEC_CHECK_FIXTURE_BYTES);
            job = (struct ss_video_decode_jpeg){VDEC_CHECK_LARGE_JPEG, VDEC_CHECK_LARGE_PIXELS, 0, 0,
                VDEC_CHECK_FIXTURE_BYTES, VD_CHECK_PIXELS};
            for (unsigned i = 0; i < VD_CHECK_FRAMES; ++i) {
                struct ss_video_decode_done done = {0};
                memset(output, VD_CHECK_UNWRITTEN, VD_CHECK_PIXELS);
                const uint64_t submitted = ss_counter_ticks();
                const int r = finish_call(decode);
                result.decode_result = (uint32_t)r;
                if (r != 1 || ss_video_decode_done(&done) != 1) break;
                if (!i) {
                    result.done = done;
                    memcpy(result.pixels, output, VD_CHECK_PIXELS);
                    recorded_first = vdec_check_record(&first) == 1;
                } else if (memcmp(output, result.pixels, VD_CHECK_PIXELS)) {
                    result.decode_result = (uint32_t)-1;
                    break;
                }
                if (done.done_ticks < submitted || done.irq_ticks < done.trigger_ticks ||
                    done.done_ticks-submitted > UINT32_MAX || done.irq_ticks-done.trigger_ticks > UINT32_MAX) {
                    result.decode_result = (uint32_t)-1;
                    break;
                }
                result.timing[i].request_ticks = (uint32_t)(done.done_ticks-submitted);
                result.timing[i].engine_ticks = (uint32_t)(done.irq_ticks-done.trigger_ticks);
                ++result.frames;
            }
        }
        result.close_result = (uint32_t)finish_call(ss_video_decode_close);
        result.status = !input || !output ? VD_CHECK_NO_REGION :
            result.frames != VD_CHECK_FRAMES ? VD_CHECK_DECODE_FAILED :
            (int)result.close_result == 1 ? VD_CHECK_DECODED : VD_CHECK_CLOSE_FAILED;
    } else {
        /* After a fault the close runs the service's one fault close, which keeps the fault and lets the session
         * end normally; after a refusal with no write it returns 1 at once. */
        result.close_result = (uint32_t)finish_call(ss_video_decode_close);
        result.status = VD_CHECK_REFUSED;
    }
    (void)ss_video_decode_fault(&result.fault_step, &result.fault_value);
    (void)vdec_check_record(&result.info);
    if (recorded_first) result.info.decode = first.decode;
    ss_finish(&result, sizeof(result));
}
