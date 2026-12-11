/* venc-h264: the video encoder's H.264 board check (include/sunstone_video_encode.h, docs/designs/video-encode.md, "The H.264
 * service"). It waits for the CPU clock owner, opens the encoder (PCK600 domain 3, PLL_VE1 at 624 MHz, identity), generates
 * VENC_H264_PICTURES source pictures of VENC_H264_WIDTH by VENC_H264_HEIGHT in NV12, each the picture of
 * apps/venc-check/frame.h moved by two columns and one row more than the one before, and streams them through
 * ss_video_encode_submit and ss_video_encode_reap on one open with the queue kept full. Picture VENC_H264_KEY asks for a new
 * coded sequence, and the service starts one itself after 29 predicted pictures. Every access unit is copied into the result,
 * with the answer's stamps, and the encoder is closed. apps/venc-check/host_h264.py decodes the stream with ffmpeg and compares
 * each picture with the source by PSNR.
 * The size is fixed per open (the part's reconstruction buffers), so a 1280 by 720 run is another image: configure with
 * -DSUNSTONE_VENC_H264_WIDTH=1280 -DSUNSTONE_VENC_H264_HEIGHT=720. The session grants the video encoder (--device video-encode),
 * lists the large regions "frame" (one slot of VENC_H264_SLOT_IN bytes per picture) and "out" (four slots of VENC_H264_SLOT_OUT
 * bytes), read-write and unfilled (--large), a run deadline (--run-us) and the result's size (--result-bytes). */
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_large.h"
#include "sunstone_video_encode.h"
#include "frame.h"
#include "record.h"
#include <string.h>

#ifndef VENC_H264_WIDTH
#define VENC_H264_WIDTH 640u
#endif
#ifndef VENC_H264_HEIGHT
#define VENC_H264_HEIGHT 480u
#endif
#define VENC_H264_PICTURES 36u
#define VENC_H264_KEY 12u                       /* the picture that asks for a new coded sequence */
#define VENC_H264_FRAME_BYTES (VENC_H264_WIDTH * VENC_H264_HEIGHT * 3u / 2u)
/* The encoder reads through the last macroblock's chroma rows. */
#define VENC_H264_CHROMA_ROWS (((VENC_H264_HEIGHT + 15u) & ~15u) / 2u)
#define VENC_H264_INPUT_EXTENT (VENC_H264_WIDTH * (VENC_H264_HEIGHT + VENC_H264_CHROMA_ROWS))
#define VENC_H264_SLOT_IN ((VENC_H264_INPUT_EXTENT + 4095u) & ~4095u)
#define VENC_H264_SLOT_OUT 1048576u
#define VENC_H264_FILES 3145728u                /* bytes of access units that the result carries */
#define VE_CHECK_CLOCK_TICKS UINT64_C(48000000) /* 2 s at 24 MHz */
#define VE_H264_MAGIC UINT32_C(0x34363248)      /* "H264" */
#define VE_H264_QUEUE 4u
enum {VE_H264_ENCODED = 1, VE_H264_REFUSED = 2, VE_H264_CLOSE_FAILED = 3, VE_H264_STREAM_FAILED = 4, VE_H264_NO_REGION = 5};
enum {VE_H264_REGION_FRAME = 0, VE_H264_REGION_OUT = 1};
/* One streamed picture: its stamps and the answer's size, status, sequence and flags (bit 0: an IDR picture). */
struct venc_h264_picture {
    uint64_t submit_ticks, trigger_ticks, irq_ticks, done_ticks, busy_ticks;
    uint32_t bytes, status, sequence, flags, file_offset;
    int32_t result;
};
struct venc_h264_result {
    uint32_t magic, stage, status, open_result, close_result, fault_step, fault_value, clock_ready;
    uint32_t width, height, pictures, key_picture, submitted, reaped, files_used, reserved;
    uint64_t clock[2], clock_ticks, generate_ticks, stream_start_ticks, stream_end_ticks;
    struct ss_video_encode_caps caps;
    struct venc_check_record info;
    struct venc_h264_picture picture[VENC_H264_PICTURES];
    uint8_t files[VENC_H264_FILES];
};
_Static_assert(sizeof(struct venc_h264_result) <= 4194304, "the result fits the session's result bytes");
_Static_assert(VENC_H264_PICTURES == 36u && VENC_H264_FILES == 3145728u, "apps/venc-check/host_h264.py reads this layout");

static int open_stream(void)
{
    return ss_video_encode_open_stream(&(const struct ss_video_encode_stream_config){.outstanding=VE_H264_QUEUE,.h264_picture_bytes=VENC_H264_SLOT_OUT});
}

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
/* Picture k: the frame of frame.h with its luma moved by (2k, k) and its chroma by (k, k) samples (apps/venc-check/host_h264.py
 * generates the same). */
static void fill_picture(uint8_t *buf, uint32_t k)
{
    for (uint32_t y = 0; y < VENC_H264_HEIGHT; ++y)
        for (uint32_t x = 0; x < VENC_H264_WIDTH; ++x) buf[(size_t)y * VENC_H264_WIDTH + x] = venc_check_y(x + 2u * k, y + k);
    uint8_t *c = buf + (size_t)VENC_H264_WIDTH * VENC_H264_HEIGHT;
    for (uint32_t cy = 0; cy < VENC_H264_CHROMA_ROWS; ++cy) {
        const uint32_t y = cy < VENC_H264_HEIGHT / 2u ? cy : VENC_H264_HEIGHT / 2u - 1u;
        for (uint32_t cx = 0; cx < VENC_H264_WIDTH / 2u; ++cx) {
            c[(size_t)cy * VENC_H264_WIDTH + 2u * cx] = venc_check_cb(cx + k, y + k);
            c[(size_t)cy * VENC_H264_WIDTH + 2u * cx + 1u] = venc_check_cr(cx + k, y + k);
        }
    }
}

void venc_h264_main(const struct ss_grant *grant);
void venc_h264_init(void);
void venc_h264_init(void) { ss_main_task(2, 8192, SS_CORE(2)); }

void venc_h264_main(const struct ss_grant *grant)
{
    (void)grant;
    static struct venc_h264_result result;
    result.magic = VE_H264_MAGIC;
    result.stage = 3;
    result.width = VENC_H264_WIDTH;
    result.height = VENC_H264_HEIGHT;
    result.pictures = VENC_H264_PICTURES;
    result.key_picture = VENC_H264_KEY;
    const uint64_t began = ss_counter_ticks();
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_live() < 0 || ss_counter_ticks() - began > VE_CHECK_CLOCK_TICKS) break;
        ss_progress();
        vTaskDelay(1);
    }
    result.clock_ticks = ss_counter_ticks() - began;
    result.clock_ready = ss_clock_ready() == 1 && !ss_throttled();
    clock_words(result.clock);
    result.open_result = (uint32_t)finish_call(open_stream);
    if ((int)result.open_result == 1) {
        (void)ss_video_encode_caps(&result.caps);
        uint8_t *frame = region(VE_H264_REGION_FRAME, (size_t)VENC_H264_PICTURES * VENC_H264_SLOT_IN);
        uint8_t *out = region(VE_H264_REGION_OUT, (size_t)VE_H264_QUEUE * VENC_H264_SLOT_OUT);
        if (frame && out) {
            const uint64_t g = ss_counter_ticks();
            for (uint32_t k = 0; k < VENC_H264_PICTURES; ++k) fill_picture(frame + (size_t)k * VENC_H264_SLOT_IN, k);
            result.generate_ticks = ss_counter_ticks() - g;
            unsigned submitted = 0, reaped = 0;
            result.stream_start_ticks = ss_counter_ticks();
            while (reaped < VENC_H264_PICTURES && ss_live() >= 0) {
                ss_progress();
                unsigned moved = 0;
                while (submitted < VENC_H264_PICTURES) {
                    const struct ss_video_encode_job j = {VE_H264_REGION_FRAME, VE_H264_REGION_OUT,
                        (uint64_t)submitted * VENC_H264_SLOT_IN, (uint64_t)(submitted % VE_H264_QUEUE) * VENC_H264_SLOT_OUT,
                        VENC_H264_FRAME_BYTES, VENC_H264_SLOT_OUT, SS_VIDEO_FORMAT_NV12, VENC_H264_WIDTH, VENC_H264_HEIGHT, 0,
                        VENC_H264_WIDTH, submitted == VENC_H264_KEY ? SS_VIDEO_ENCODE_KEY : 0u, SS_VIDEO_CODEC_H264};
                    const int r = ss_video_encode_submit(&j);
                    if (r != 1) { if (r < 0) reaped = VENC_H264_PICTURES; break; }
                    ++submitted;
                    moved = 1;
                }
                struct ss_video_encode_done d;
                for (;;) {
                    const int r = ss_video_encode_reap(&d);
                    if (r == 0) break;
                    struct venc_h264_picture *p = &result.picture[reaped];
                    p->result = r;
                    p->submit_ticks = d.submit_ticks; p->trigger_ticks = d.trigger_ticks; p->irq_ticks = d.irq_ticks;
                    p->done_ticks = d.done_ticks; p->busy_ticks = d.busy_ticks;
                    p->bytes = d.output_bytes; p->status = d.status; p->sequence = d.sequence; p->flags = d.flags;
                    if (r == 1 && result.files_used + d.output_bytes <= VENC_H264_FILES) {
                        p->file_offset = result.files_used + 1u;
                        memcpy(result.files + result.files_used, out + (uint64_t)(reaped % VE_H264_QUEUE) * VENC_H264_SLOT_OUT,
                               d.output_bytes);
                        result.files_used += d.output_bytes;
                    }
                    ++reaped;
                    moved = 1;
                    if (r < 0) { reaped = VENC_H264_PICTURES; break; }
                }
                result.submitted = submitted;
                result.reaped = reaped;
                if (!moved) ss_video_encode_wait(100000);
            }
            result.stream_end_ticks = ss_counter_ticks();
        }
        result.close_result = (uint32_t)finish_call(ss_video_encode_close);
        result.status = !frame || !out ? VE_H264_NO_REGION :
            result.submitted != VENC_H264_PICTURES || result.reaped != VENC_H264_PICTURES ? VE_H264_STREAM_FAILED :
            (int)result.close_result == 1 ? VE_H264_ENCODED : VE_H264_CLOSE_FAILED;
    } else {
        result.close_result = (uint32_t)finish_call(ss_video_encode_close);
        result.status = VE_H264_REFUSED;
    }
    (void)ss_video_encode_fault(&result.fault_step, &result.fault_value);
    (void)venc_check_record(&result.info);
    ss_finish(&result, sizeof(result));
}
