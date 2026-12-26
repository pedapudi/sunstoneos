/* venc-check: the video encoder board check on the SunstoneOS interface (include/sunstone_video_encode.h,
 * docs/designs/video-encode.md) and its board record (apps/venc-check/record.h). It waits for the CPU clock owner to
 * finish the boot's raise of the clusters, opens the encoder (which powers PCK600 domain 3, cold-starts it with PLL_VE1 at
 * 624 MHz and reads its identity) and then:
 *   1. generates the smooth 640 by 480 NV12 picture of apps/venc-check/frame.h in the memory "frame" and the textured
 *      variant beside it. G2D scales the smooth frame before the encoder reads the same NV12 planes.
 *   2. streams VENC_CHECK_STREAM pictures through ss_video_encode_submit and ss_video_encode_reap, three smooth ones for
 *      every textured one, keeping the queue full, and records each picture's stamps;
 *   3. encodes one picture each of a grid of sizes, strides, formats and qualities (VENC_CHECK_GRID), and streams
 *      VENC_CHECK_STREAM720 pictures of 1280 by 720;
 *   4. closes the encoder (also after a failed open or encode) and returns the record, the stamps, the smooth file and the
 *      first textured file.
 * Every smooth picture must come out as the first did (the later ones are started with only the addresses reprogrammed), and
 * every textured one as the first textured one. apps/venc-check/host.py decodes the result.
 * It takes the memories "frame" and "jpeg" with ss_memory_acquire and declares its result with ss_result_bytes. */
#include "client.h"
#include "sunstone_g2d.h"

#define VE_CHECK_MAGIC UINT32_C(0x4b434556)     /* "VECK" */
#define VE_CHECK_STREAM 64u                     /* pictures in the stream */
#define VE_CHECK_QUEUE 4u                      /* depth of the 720p frame backing */
#define VE_CHECK_STREAM720 32u                  /* pictures in the 1280 by 720 stream */
#define VE_CHECK_GRID 8u                        /* pictures of the grid */
#define VE_CHECK_FILES 1048576u                 /* result bytes shared by the grid files and the preview */
#define VE_CHECK_SMOOTH_MAX 32768u              /* the largest smooth file the result carries */
#define VE_CHECK_TEXTURED_MAX 262144u           /* the largest textured file the result carries; also each output slot */
#define VE_CHECK_SLOT_OUT 262144u               /* output slot bytes: 8 slots in the 2 MiB memory "jpeg" */
#define VE_CHECK_SMOOTH_OUT 65536u              /* the capacity a smooth picture's job gives the file */
#define VE_CHECK_SLOT_IN 524288u                /* input slot bytes: smooth at 0, textured at this offset */
#define VE_CHECK_UNWRITTEN 0x5au
enum {VE_CHECK_ENCODED = 1, VE_CHECK_REFUSED = 2, VE_CHECK_CLOSE_FAILED = 3, VE_CHECK_ENCODE_FAILED = 4,
      VE_CHECK_NO_MEMORY = 5, VE_CHECK_STREAM_FAILED = 6, VE_CHECK_PREVIEW_FAILED = 7};
/* Eight unwritten pixels at each end of the row share cache lines with the image. */
enum { OW = VENC_CHECK_WIDTH / 4, OH = VENC_CHECK_HEIGHT / 4, BORDER = 8, PITCH = (OW + 2 * BORDER) * 4 };
/* One streamed picture: the stamps of its answer, and the first eight bytes of the file's SHA-256. */
struct venc_check_picture {
    uint64_t submit_ticks, trigger_ticks, irq_ticks, done_ticks, busy_ticks;
    uint32_t bytes, status, sequence, textured, same; /* same: 1 when the file equals the stream's first picture of its kind */
    int32_t result;
    uint8_t sha[8];
};
/* One picture of the grid: its parameters, the answer's stamps, and where its file lies in the result's file area. */
struct venc_check_entry {
    uint32_t width, height, stride, format, quality, textured;
    int32_t result;
    uint32_t bytes, file_offset, status, sequence, reserved;
    uint64_t submit_ticks, trigger_ticks, irq_ticks, done_ticks, busy_ticks;
    uint8_t sha[8];
};
struct video_encode_check_result {
    uint32_t magic, stage, status, open_result, close_result, fault_step, fault_value, encode_result;
    uint32_t clock_ready, frame_sum, frame_xor, jpeg_bytes;
    uint64_t clock[2], clock_ticks;
    uint64_t generate_ticks, call_ticks;
    struct ss_video_encode_caps caps;
    struct ss_video_encode_done done;
    struct venc_check_record info;
    /* The stream: pictures submitted and answered, the counter at its start and end, the textured file's size and the
     * checksum of the textured frame. */
    uint32_t stream_submitted, stream_reaped, textured_bytes, textured_sum;
    uint64_t stream_start_ticks, stream_end_ticks;
    struct venc_check_picture pictures[VE_CHECK_STREAM];
    uint32_t grid_count, stream720_reaped;
    uint64_t stream720_start_ticks, stream720_end_ticks;
    struct venc_check_entry grid[VE_CHECK_GRID];
    struct venc_check_picture pictures720[VE_CHECK_STREAM720];
    uint8_t jpeg[VE_CHECK_SMOOTH_MAX];
    uint8_t textured[VE_CHECK_TEXTURED_MAX];
    uint8_t files[VE_CHECK_FILES - OH * PITCH];
    uint8_t preview[OH * PITCH];
};
/* The result carries the files, so it is larger than the OS's fixed 48-byte record. */
const uint32_t ss_result_bytes = sizeof(struct video_encode_check_result);

/* Borrow the output allocation before the first encoder submission. A failed
 * G2D close leaves both allocations untouched for shutdown. */
static int preview(const struct ss_video_encode_job *j, uint8_t *pixels)
{
    const struct ss_g2d_job scale = {
        .op = SS_G2D_CONVERT, .csc = SS_G2D_CSC_BT601_FULL,
        .source = {.base = j->input_base, .offset = j->input_offset, .format = SS_G2D_FORMAT_NV12,
                   .width = j->width, .height = j->height, .stride = j->stride,
                   .chroma_offset = j->input_offset + (uint64_t)j->stride * j->height, .chroma_stride = j->stride},
        .output = {.base = j->output_base, .width = PITCH / 4, .height = OH, .stride = PITCH},
        .w = j->width, .h = j->height, .dx = BORDER, .ow = OW, .oh = OH};
    /* Use the same 100 ms per operation as g2d-convert. */
    const int ok = ss_g2d_open_until(NULL, ss_now_us() + 100000) == 1 &&
                   ss_g2d_run_until(&scale, NULL, ss_now_us() + 100000) == 1;
    if (ss_g2d_close(NULL) != 1 || !ok) return 0;
    memcpy(pixels, (const void *)(uintptr_t)j->output_base, OH * PITCH);
    return 1;
}

/* Each isolated picture starts with an empty queue. */
static int encode(const struct ss_video_encode_job *job, struct ss_video_encode_done *done)
{
    return ss_video_encode_submit(job) == 1 ? reap_picture(done) : -1;
}

static void record_picture(struct venc_check_picture *p, unsigned textured, int result,
                           const struct ss_video_encode_done *d)
{
    p->result = result;
    p->textured = textured;
    p->submit_ticks = d->submit_ticks;
    p->trigger_ticks = d->trigger_ticks;
    p->irq_ticks = d->irq_ticks;
    p->done_ticks = d->done_ticks;
    p->busy_ticks = d->busy_ticks;
    p->bytes = d->output_bytes;
    p->status = d->status;
    p->sequence = d->sequence;
    memcpy(p->sha, d->sha256, sizeof(p->sha));
}


/* One picture of a format into buf: the luma rows, then the chroma at stride * height, with the part's last column and the
 * sample before the stride's padding repeated into the padding (apps/venc-check/host.py generates the same). */
static void fill_picture(uint8_t *buf, uint32_t w, uint32_t h, uint32_t stride, uint32_t format)
{
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < stride; ++x) buf[(size_t)y * stride + x] = venc_check_y(x < w ? x : w - 1u, y);
    uint8_t *c = buf + (size_t)stride * h;
    const uint32_t cw = (w + 1u) / 2u, ch = (h + 1u) / 2u, pitch = stride / 2u;
    for (uint32_t cy = 0; cy < ch; ++cy)
        for (uint32_t cx = 0; cx < pitch; ++cx) {
            const uint32_t sx = cx < cw ? cx : cw - 1u;
            const uint8_t cb = venc_check_cb(sx, cy), cr = venc_check_cr(sx, cy);
            if (format == SS_VIDEO_FORMAT_NV12 || format == SS_VIDEO_FORMAT_NV21) {
                c[(size_t)cy * stride + 2u * cx] = format == SS_VIDEO_FORMAT_NV12 ? cb : cr;
                c[(size_t)cy * stride + 2u * cx + 1u] = format == SS_VIDEO_FORMAT_NV12 ? cr : cb;
            } else {
                c[(size_t)cy * pitch + cx] = format == SS_VIDEO_FORMAT_I420 ? cb : cr;
                c[(size_t)stride * h / 4u + (size_t)cy * pitch + cx] = format == SS_VIDEO_FORMAT_I420 ? cr : cb;
            }
        }
}
struct grid_config { uint32_t width, height, stride, format, quality; };
static const struct grid_config grid_configs[VE_CHECK_GRID] = {
    {1280, 720, 1280, SS_VIDEO_FORMAT_NV12, 75}, {1920, 1080, 1920, SS_VIDEO_FORMAT_I420, 90},
    {320, 240, 320, SS_VIDEO_FORMAT_NV21, 50},   {176, 144, 176, SS_VIDEO_FORMAT_YV12, 25},
    {100, 50, 112, SS_VIDEO_FORMAT_NV12, 75},    {64, 64, 64, SS_VIDEO_FORMAT_I420, 99},
    {640, 480, 640, SS_VIDEO_FORMAT_NV21, 10},   {1024, 16, 1024, SS_VIDEO_FORMAT_YV12, 75}};
#define VE_CHECK_720_IN 0x180000u  /* input slot bytes of the 1280 by 720 stream: 1.5 MiB, four of them */
#define VE_CHECK_720_OUT0 1048576u /* the stream's output slots follow the grid's 1 MiB output */
/* The input memory holds the 720p stream's four slots, the most any step reads: the grid's largest picture (1920 by
 * 1080, 4:2:0) and the two 640 by 480 slots fit in it. The output memory holds the eight output slots, which the 720p
 * stream's slots after the grid's 1 MiB also fill. */
#define VE_CHECK_FRAME_MEMORY ((size_t)VE_CHECK_QUEUE * VE_CHECK_720_IN)
#define VE_CHECK_JPEG_MEMORY (8u * VE_CHECK_SLOT_OUT)
_Static_assert(VE_CHECK_FRAME_MEMORY >= 1920u * 1080u * 3u / 2u && VE_CHECK_FRAME_MEMORY >= VE_CHECK_SLOT_IN + VENC_CHECK_FRAME_BYTES &&
               VE_CHECK_JPEG_MEMORY >= OH * PITCH && VE_CHECK_JPEG_MEMORY >= VE_CHECK_720_OUT0 + VE_CHECK_QUEUE * VE_CHECK_SLOT_OUT,
               "the memories hold every step");

void venc_check_main(void);
void venc_check_init(void);

/* The main task on core 2 with an 8 KiB stack. */
void venc_check_init(void)
{
    ss_main_task(2, 65536, SS_CORE(2));
}

void venc_check_main(void)
{
    static struct video_encode_check_result result;
    result.magic = VE_CHECK_MAGIC;
    result.stage = 3;
    result.clock_ready = wait_for_clock(result.clock, &result.clock_ticks);
    const struct ss_video_encode_stream_config config = {.outstanding = VE_CHECK_QUEUE};
    result.open_result = (uint32_t)ss_video_encode_open_stream(&config);
    if ((int)result.open_result == 1) {
        (void)ss_video_encode_caps(&result.caps);
        uint8_t *frame = memory(VE_CHECK_FRAME_MEMORY), *jpeg = memory(VE_CHECK_JPEG_MEMORY);
        if (frame && jpeg) {
            const uint64_t g = ss_counter_ticks();
            venc_check_fill(frame);
            result.generate_ticks = ss_counter_ticks() - g;
            venc_check_fill_textured(frame + VE_CHECK_SLOT_IN);
            memset(jpeg, VE_CHECK_UNWRITTEN, OH * PITCH);
            /* 1. The smooth picture alone: the executor's full sequence. */
            const struct ss_video_encode_job job = {(uintptr_t)frame, (uintptr_t)jpeg, 0, 0,
                VENC_CHECK_FRAME_BYTES, VE_CHECK_SMOOTH_OUT, SS_VIDEO_FORMAT_NV12, VENC_CHECK_WIDTH, VENC_CHECK_HEIGHT, 75,
                VENC_CHECK_WIDTH, SS_VIDEO_ENCODE_HASH, SS_VIDEO_CODEC_JPEG};
            if (!preview(&job, result.preview)) {
                result.status = VE_CHECK_PREVIEW_FAILED;
                goto close;
            }
            memset(jpeg, VE_CHECK_UNWRITTEN, VE_CHECK_JPEG_MEMORY);
            for (uint32_t i = 0; i < VENC_CHECK_FRAME_BYTES; ++i) {
                result.frame_sum += frame[i];
                result.frame_xor ^= (uint32_t)frame[i] << ((i & 3u) * 8u);
                result.textured_sum += frame[VE_CHECK_SLOT_IN + i];
            }
            const uint64_t c = ss_counter_ticks();
            result.encode_result = (uint32_t)encode(&job, &result.done);
            result.call_ticks = ss_counter_ticks() - c;
            result.jpeg_bytes = result.done.output_bytes;
            if ((int)result.encode_result == 1 && result.jpeg_bytes <= VE_CHECK_SMOOTH_MAX)
                memcpy(result.jpeg, jpeg, result.jpeg_bytes);
            /* 2. The stream, with the queue kept full. Picture k reads slot (k % 4 == 3 ? textured : smooth) and writes
             * output slot k % 8; a slot is read back (the first textured file) when its picture is reaped, before the
             * ring comes round to it. */
            if ((int)result.encode_result == 1) {
                unsigned submitted = 0, reaped = 0;
                result.stream_start_ticks = ss_counter_ticks();
                while (reaped < VE_CHECK_STREAM) {
                    if (submitted < VE_CHECK_STREAM && submitted - reaped < VE_CHECK_QUEUE) {
                        const unsigned textured = submitted % 4u == 3u;
                        const struct ss_video_encode_job j = {(uintptr_t)frame, (uintptr_t)jpeg,
                            textured ? VE_CHECK_SLOT_IN : 0, (uint64_t)(submitted % 8u) * VE_CHECK_SLOT_OUT,
                            VENC_CHECK_FRAME_BYTES, textured ? VE_CHECK_SLOT_OUT : VE_CHECK_SMOOTH_OUT, SS_VIDEO_FORMAT_NV12,
                            VENC_CHECK_WIDTH, VENC_CHECK_HEIGHT, 75, VENC_CHECK_WIDTH, 0, SS_VIDEO_CODEC_JPEG};
                        if (ss_video_encode_submit(&j) != 1) break;
                        ++submitted;
                        continue;
                    }
                    ss_progress();
                    struct ss_video_encode_done d = {0};
                    const int r = reap_picture(&d);
                    const unsigned textured = reaped % 4u == 3u;
                    record_picture(&result.pictures[reaped], textured, r, &d);
                    const uint8_t *file = jpeg + (uint64_t)(reaped % 8u) * VE_CHECK_SLOT_OUT;
                    if (r == 1 && textured && !result.textured_bytes && d.output_bytes <= VE_CHECK_TEXTURED_MAX) {
                        result.textured_bytes = d.output_bytes;
                        memcpy(result.textured, file, d.output_bytes);
                    }
                    /* Every smooth file must be the full sequence's (the single picture above), every textured one the first. */
                    if (r == 1)
                        result.pictures[reaped].same = textured ? (d.output_bytes == result.textured_bytes &&
                            !memcmp(result.textured, file, d.output_bytes))
                            : (d.output_bytes == result.jpeg_bytes && !memcmp(result.jpeg, file, d.output_bytes));
                    ++reaped;
                    if (r != 1) break;
                }
                result.stream_end_ticks = ss_counter_ticks();
                result.stream_submitted = submitted;
                result.stream_reaped = reaped;
            }
        }

        if (frame && jpeg && result.stream_reaped == VE_CHECK_STREAM && result.pictures[VE_CHECK_STREAM - 1].result == 1) {
            /* 3. The grid: one picture per configuration, alone. Each starts after a picture of other parameters, so the
             * stream start writes the size, format and quantiser words that changed. */
            unsigned used = 0;
            for (unsigned g = 0; g < VE_CHECK_GRID; ++g) {
                const struct grid_config *cfg = &grid_configs[g];
                struct venc_check_entry *e = &result.grid[g];
                e->width = cfg->width; e->height = cfg->height; e->stride = cfg->stride;
                e->format = cfg->format; e->quality = cfg->quality;
                const uint32_t planes = (uint32_t)(((uint64_t)cfg->stride * cfg->height * 3u + 1u) / 2u);
                fill_picture(frame, cfg->width, cfg->height, cfg->stride, cfg->format);
                const struct ss_video_encode_job job = {(uintptr_t)frame, (uintptr_t)jpeg, 0, 0, planes, 1048576u,
                    cfg->format, cfg->width, cfg->height, cfg->quality, cfg->stride, 0, SS_VIDEO_CODEC_JPEG};
                struct ss_video_encode_done d = {0};
                const int r = encode(&job, &d);
                e->result = r;
                e->bytes = d.output_bytes; e->status = d.status; e->sequence = d.sequence;
                e->submit_ticks = d.submit_ticks; e->trigger_ticks = d.trigger_ticks; e->irq_ticks = d.irq_ticks;
                e->done_ticks = d.done_ticks; e->busy_ticks = d.busy_ticks;
                memcpy(e->sha, d.sha256, sizeof(e->sha));
                if (r == 1 && used + d.output_bytes <= sizeof(result.files)) {
                    e->file_offset = used + 1u;
                    memcpy(result.files + used, jpeg, d.output_bytes);
                    used += (d.output_bytes + 7u) & ~7u;
                }
                ++result.grid_count;
                if (r != 1) break;
            }
            /* 4. The 1280 by 720 stream, four pictures ahead. */
            if (result.grid_count == VE_CHECK_GRID && result.grid[VE_CHECK_GRID - 1].result == 1) {
                for (unsigned k = 0; k < VE_CHECK_QUEUE; ++k)
                    fill_picture(frame + (size_t)k * VE_CHECK_720_IN, 1280, 720, 1280, SS_VIDEO_FORMAT_NV12);
                static uint8_t first720[131072];
                uint32_t first720_bytes = 0;
                unsigned submitted = 0, reaped = 0;
                result.stream720_start_ticks = ss_counter_ticks();
                while (reaped < VE_CHECK_STREAM720) {
                    if (submitted < VE_CHECK_STREAM720 && submitted - reaped < VE_CHECK_QUEUE) {
                        const struct ss_video_encode_job j = {(uintptr_t)frame, (uintptr_t)jpeg,
                            (uint64_t)(submitted % VE_CHECK_QUEUE) * VE_CHECK_720_IN, VE_CHECK_720_OUT0 + (uint64_t)(submitted % VE_CHECK_QUEUE) * VE_CHECK_SLOT_OUT,
                            1382400u, VE_CHECK_SLOT_OUT, SS_VIDEO_FORMAT_NV12, 1280, 720, 75, 1280, 0, SS_VIDEO_CODEC_JPEG};
                        if (ss_video_encode_submit(&j) != 1) break;
                        ++submitted;
                        continue;
                    }
                    ss_progress();
                    struct ss_video_encode_done d = {0};
                    const int r = reap_picture(&d);
                    struct venc_check_picture *p = &result.pictures720[reaped];
                    record_picture(p, 0, r, &d);
                    const uint8_t *file = jpeg + VE_CHECK_720_OUT0 + (uint64_t)(reaped % VE_CHECK_QUEUE) * VE_CHECK_SLOT_OUT;
                    if (r == 1 && reaped == 0 && d.output_bytes <= sizeof(first720)) {
                        first720_bytes = d.output_bytes;
                        memcpy(first720, file, d.output_bytes);
                    }
                    if (r == 1) p->same = d.output_bytes == first720_bytes && !memcmp(first720, file, d.output_bytes);
                    ++reaped;
                    if (r != 1) break;
                }
                result.stream720_end_ticks = ss_counter_ticks();
                result.stream720_reaped = reaped;
            }
        }
close:
        result.close_result = (uint32_t)close_encoder(&result.fault_step, &result.fault_value);
        if (result.status == VE_CHECK_PREVIEW_FAILED) {
            if (result.close_result == 1) (void)ss_g2d_fault(&result.fault_step, &result.fault_value);
        } else result.status = !frame || !jpeg ? VE_CHECK_NO_MEMORY :
            (int)result.encode_result != 1 ? VE_CHECK_ENCODE_FAILED :
            result.stream_submitted != VE_CHECK_STREAM || result.stream_reaped != VE_CHECK_STREAM ||
            result.grid_count != VE_CHECK_GRID || result.stream720_reaped != VE_CHECK_STREAM720 ||
            result.pictures720[VE_CHECK_STREAM720 - 1].result != 1 ? VE_CHECK_STREAM_FAILED :
            (int)result.close_result == 1 ? VE_CHECK_ENCODED : VE_CHECK_CLOSE_FAILED;
    } else {
        result.close_result = (uint32_t)close_encoder(&result.fault_step, &result.fault_value);
        result.status = VE_CHECK_REFUSED;
    }
    (void)venc_check_record(&result.info);
    ss_finish(&result, sizeof(result));
}
