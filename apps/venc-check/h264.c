/* venc-h264: the video encoder's H.264 board check (include/sunstone_video_encode.h, docs/designs/video-encode.md, "The H.264
 * service"). It waits for the CPU clock owner, opens the encoder (PCK600 domain 3, PLL_VE1 at 624 MHz, identity), generates
 * VENC_H264_PICTURES source pictures of VENC_H264_WIDTH by VENC_H264_HEIGHT in NV12, each the picture of
 * apps/venc-check/frame.h moved by two columns and one row more than the one before, and streams them through
 * ss_video_encode_submit and ss_video_encode_reap on one open with the queue kept full. Picture VENC_H264_KEY asks for a new
 * coded sequence, and the service starts one itself after 29 predicted pictures. Every access unit is copied into the result,
 * with the answer's stamps, and the encoder is closed. apps/venc-check/host_h264.py decodes the stream with ffmpeg and compares
 * each picture with the source by PSNR. At 640 by 480 the first picture is also the JPEG check's input.
 * After the timed stream, reopen the encoder and append that JPEG to the result.
 * The size is fixed per open (the part's reconstruction buffers), so a 1280 by 720 run is another image: configure with
 * -DSUNSTONE_VENC_H264_WIDTH=1280 -DSUNSTONE_VENC_H264_HEIGHT=720. It takes the memories "frame" (one slot of VENC_H264_SLOT_IN
 * bytes per picture) and "out" (four slots of VENC_H264_SLOT_OUT bytes) with ss_memory_acquire and declares its result with
 * ss_result_bytes. */
#include "client.h"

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
#define VE_H264_MAGIC UINT32_C(0x34363248)      /* "H264" */
#define VE_H264_QUEUE 4u
enum {VE_H264_ENCODED = 1, VE_H264_REFUSED = 2, VE_H264_CLOSE_FAILED = 3, VE_H264_STREAM_FAILED = 4, VE_H264_NO_MEMORY = 5};
/* One streamed picture: its stamps and the answer's size, status, sequence and flags (bit 0: an IDR picture). */
struct venc_h264_picture {
    uint64_t submit_ticks, trigger_ticks, irq_ticks, done_ticks, busy_ticks;
    uint32_t bytes, status, sequence, flags, file_offset;
    int32_t result;
};
struct venc_h264_result {
    uint32_t magic, stage, status, open_result, close_result, fault_step, fault_value, clock_ready;
    uint32_t width, height, pictures, key_picture, submitted, reaped, files_used, jpeg_bytes;
    uint64_t clock[2], clock_ticks, generate_ticks, stream_start_ticks, stream_end_ticks;
    struct ss_video_encode_caps caps;
    struct venc_check_record info;
    struct venc_h264_picture picture[VENC_H264_PICTURES];
    uint8_t files[VENC_H264_FILES];
};
/* The result carries the stream, so it is larger than the OS's fixed 48-byte record. */
const uint32_t ss_result_bytes = sizeof(struct venc_h264_result);
_Static_assert(VENC_H264_PICTURES == 36u && VENC_H264_FILES == 3145728u, "apps/venc-check/host_h264.py reads this layout");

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

/* The first stream has closed and its capture is complete. Use the same allocations
 * for direct JPEG output after the H.264 owner has returned its private ring. */
static void reopen_jpeg(struct venc_h264_result *r, uint8_t *frame, uint8_t *out)
{
    const struct ss_video_encode_stream_config config = {.outstanding = 1};
    const struct ss_video_encode_job job = {(uintptr_t)frame, (uintptr_t)out, 0, 0,
        VENC_CHECK_FRAME_BYTES, 65536u, SS_VIDEO_FORMAT_NV12, VENC_CHECK_WIDTH, VENC_CHECK_HEIGHT,
        75, VENC_CHECK_WIDTH, 0, SS_VIDEO_CODEC_JPEG};
    struct ss_video_encode_done d = {0};
    r->stage = 4;
    const int opened = ss_video_encode_open_stream(&config);
    const int encoded = opened == 1 && ss_video_encode_submit(&job) == 1 && reap_picture(&d) == 1;
    if (close_encoder(&r->fault_step, &r->fault_value) != 1) r->status = VE_H264_CLOSE_FAILED;
    else if (opened != 1) r->status = VE_H264_REFUSED;
    else if (!encoded || d.sequence || d.width != job.width || d.height != job.height ||
             d.trigger_ticks < r->info.closed_ticks || d.irq_ticks <= d.trigger_ticks || d.done_ticks < d.irq_ticks ||
             !d.output_bytes || d.output_bytes > job.output_bytes || d.output_bytes > sizeof(r->files) - r->files_used)
        r->status = VE_H264_STREAM_FAILED;
    else {
        r->jpeg_bytes = d.output_bytes;
        memcpy(r->files + r->files_used, out, d.output_bytes);
    }
}

void venc_h264_main(void);
void venc_h264_init(void);
void venc_h264_init(void) { ss_main_task(2, 65536, SS_CORE(2)); }

void venc_h264_main(void)
{
    static struct venc_h264_result result;
    uint8_t *frame = NULL, *out = NULL;
    result.magic = VE_H264_MAGIC;
    result.stage = 3;
    result.width = VENC_H264_WIDTH;
    result.height = VENC_H264_HEIGHT;
    result.pictures = VENC_H264_PICTURES;
    result.key_picture = VENC_H264_KEY;
    result.clock_ready = wait_for_clock(result.clock, &result.clock_ticks);
    const struct ss_video_encode_stream_config config = {.outstanding = VE_H264_QUEUE, .h264_picture_bytes = VENC_H264_SLOT_OUT};
    result.open_result = (uint32_t)ss_video_encode_open_stream(&config);
    if ((int)result.open_result == 1) {
        (void)ss_video_encode_caps(&result.caps);
        frame = memory((size_t)VENC_H264_PICTURES * VENC_H264_SLOT_IN);
        out = memory((size_t)VE_H264_QUEUE * VENC_H264_SLOT_OUT);
        if (frame && out) {
            const uint64_t g = ss_counter_ticks();
            for (uint32_t k = 0; k < VENC_H264_PICTURES; ++k) fill_picture(frame + (size_t)k * VENC_H264_SLOT_IN, k);
            result.generate_ticks = ss_counter_ticks() - g;
            unsigned submitted = 0, reaped = 0;
            result.stream_start_ticks = ss_counter_ticks();
            while (reaped < VENC_H264_PICTURES) {
                if (submitted < VENC_H264_PICTURES && submitted - reaped < VE_H264_QUEUE) {
                    const struct ss_video_encode_job j = {(uintptr_t)frame, (uintptr_t)out,
                        (uint64_t)submitted * VENC_H264_SLOT_IN, (uint64_t)(submitted % VE_H264_QUEUE) * VENC_H264_SLOT_OUT,
                        VENC_H264_FRAME_BYTES, VENC_H264_SLOT_OUT, SS_VIDEO_FORMAT_NV12, VENC_H264_WIDTH, VENC_H264_HEIGHT, 0,
                        VENC_H264_WIDTH, submitted == VENC_H264_KEY ? SS_VIDEO_ENCODE_KEY : 0u, SS_VIDEO_CODEC_H264};
                    if (ss_video_encode_submit(&j) != 1) break;
                    ++submitted;
                    continue;
                }
                ss_progress();
                struct ss_video_encode_done d = {0};
                const int r = reap_picture(&d);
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
                if (r != 1) break;
            }
            result.stream_end_ticks = ss_counter_ticks();
            result.submitted = submitted;
            result.reaped = reaped;
        }
        result.close_result = (uint32_t)close_encoder(&result.fault_step, &result.fault_value);
        result.status = !frame || !out ? VE_H264_NO_MEMORY :
            result.submitted != VENC_H264_PICTURES || result.reaped != VENC_H264_PICTURES ||
            result.picture[VENC_H264_PICTURES - 1].result != 1 ? VE_H264_STREAM_FAILED :
            (int)result.close_result == 1 ? VE_H264_ENCODED : VE_H264_CLOSE_FAILED;
    } else {
        result.close_result = (uint32_t)close_encoder(&result.fault_step, &result.fault_value);
        result.status = VE_H264_REFUSED;
    }
    (void)venc_check_record(&result.info);
    if (result.status == VE_H264_ENCODED && result.width == VENC_CHECK_WIDTH && result.height == VENC_CHECK_HEIGHT)
        reopen_jpeg(&result, frame, out);
    ss_finish(&result, sizeof(result));
}
