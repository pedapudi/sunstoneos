#include "vision.h"
#include "input.h"
#include "sunstone_usb_camera.h"
#include "sunstone_csi_camera.h"
#include "sunstone_g2d.h"
#include "sunstone_video_decode.h"

enum {
    WIDTH = 1920, HEIGHT = 1080, LUMA = WIDTH * HEIGHT, YU12 = LUMA * 3 / 2,
    JPEG_LIMIT = 2 * LUMA, PIXELS = VISION_SIDE * VISION_SIDE,
    /* A fourfold reduction keeps one filter phase and drops no rows before scaling. */
    CROP = 4 * VISION_SIDE
};

static void *source, *argb;
static int camera_mode;
static int mixer_attempted, decoder_attempted;
static struct ss_video_decode_jpeg pictures[2];
static struct ss_g2d_job convert;

static uint64_t deadline(void)
{
    return ss_counter_ticks() / 24 + 250000;
}

int vision_open(int live)
{
    static const char *const paths[] = {"/input/jpeg", "/input/jpeg2"};
    camera_mode = live;
    if (vision_is_csi(live)) return 1;
    size_t total = YU12;
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t bytes;
        int directory;
        if (ss_file_stat(paths[i], &bytes, &directory) || directory || !bytes ||
            bytes > YU12 + JPEG_LIMIT - total) return -1;
        pictures[i].input_offset = total;
        pictures[i].input_bytes = (uint32_t)bytes;
        total += bytes;
    }
    /* Separate allocations give G2D read-only access to the planes and both JPEGs. */
    const unsigned rw = SS_MEMORY_READ | SS_MEMORY_WRITE;
    if (ss_memory_acquire(live == UVC ? YU12 + JPEG_LIMIT : total, rw, &source) != SS_MEMORY_OK ||
        ss_memory_acquire(4 * PIXELS, rw, &argb) != SS_MEMORY_OK) return -2;
    for (unsigned i = 0; i < 2; ++i) {
        struct ss_video_decode_jpeg *p = &pictures[i];
        p->input_base = p->output_base = (uintptr_t)source;
        p->output_bytes = YU12;
        if (load_input(paths[i], (uint8_t *)source + p->input_offset, p->input_bytes) != 1) return -3;
    }
    convert = (struct ss_g2d_job){
        .op = SS_G2D_CONVERT, .csc = SS_G2D_CSC_BT601_FULL,
        .source = {.base = (uintptr_t)source, .format = SS_G2D_FORMAT_YU12,
                   .width = WIDTH, .height = HEIGHT, .stride = WIDTH,
                   .chroma_offset = LUMA, .chroma_stride = WIDTH / 2},
        .sx = (WIDTH - CROP) / 2, .sy = (HEIGHT - CROP) / 2, .w = CROP, .h = CROP,
        .output = {.base = (uintptr_t)argb, .width = VISION_SIDE, .height = VISION_SIDE,
                   .stride = 4 * VISION_SIDE},
        .ow = VISION_SIDE, .oh = VISION_SIDE
    };
    struct ss_g2d_info info;
    mixer_attempted = 1;
    if (ss_g2d_open_until(&info, deadline()) != 1) return -4;
    decoder_attempted = 1;
    if (ss_video_decode_open_until(deadline()) != 1) return -5;
    return 1;
}

#ifndef SUNSTONE_OMIT_CAMERA
static struct sunstone_camera csi;
enum { RAW_WIDTH = 640, RAW_HEIGHT = 480 };

static void pack_raw10(const uint16_t *raw, uint8_t *dst)
{
    /* The centered 448-square starts on a BGGR cell. Each cell gives one
     * RGB pixel with the two green sites averaged before reducing to 8 bits. */
    raw += (RAW_HEIGHT / 2 - VISION_SIDE) * RAW_WIDTH + RAW_WIDTH / 2 - VISION_SIDE;
    for (unsigned y = 0; y < VISION_SIDE; ++y, raw += 2 * RAW_WIDTH) {
        for (unsigned x = 0; x < VISION_SIDE; ++x) {
            const uint16_t *p = raw + 2 * x;
            unsigned i = y * VISION_SIDE + x;
            dst[i] = p[RAW_WIDTH + 1] >> 2;
            dst[PIXELS + i] = (p[1] + p[RAW_WIDTH]) >> 3;
            dst[2 * PIXELS + i] = p[0] >> 2;
        }
    }
}

static int capture_csi(struct capture *last, uint8_t *dst, uint64_t from_us, uint64_t until_us)
{
    if (!last->sequence) {
        const struct sunstone_camera_mode mode = {RAW_WIDTH, RAW_HEIGHT, SUNSTONE_CAMERA_SBGGR10, 0, 0};
        if (ss_csi_camera_open(0, 25000000, &csi) != 1) return -20;
        int started = camera_mode == CSI_AUTO ? ss_csi_camera_start_auto(&mode, until_us)
                                             : csi.ops->start(csi.context, &mode, until_us);
        if (started != 1) return -21;
    }
    while (ss_counter_ticks() / 24 < until_us) {
        struct sunstone_camera_frame f;
        int got = csi.ops->next(csi.context, &f, until_us);
        if (got != 1) return got ? -22 : 0;
        const uint64_t received = ss_counter_ticks();
        int valid = f.sequence > last->sequence && f.completed_us > last->completed_us &&
                    f.completed_us <= received / 24 && f.dropped >= last->dropped && f.plane[0] &&
                    f.stride[0] == 2 * RAW_WIDTH && f.bytes[0] == RAW_HEIGHT * f.stride[0];
        if (valid && f.completed_us >= from_us && f.completed_us < until_us)
            pack_raw10((const uint16_t *)f.plane[0], dst);
        if (csi.ops->release(csi.context, f.token, deadline()) != 1) return -23;
        if (!valid) return -24;
        if (f.completed_us < from_us) continue;
        if (f.completed_us >= until_us) return 0;
        *last = (struct capture){f.sequence, f.completed_us, f.dropped, received};
        return 1;
    }
    return 0;
}
#endif

int vision_capture(struct capture *last, uint8_t *dst, uint64_t from_us, uint64_t until_us)
{
#ifndef SUNSTONE_OMIT_CAMERA
    if (vision_is_csi(camera_mode)) return capture_csi(last, dst, from_us, until_us);
#else
    (void)dst;
    if (vision_is_csi(camera_mode)) return -20;
#endif
    if (!last->sequence) {
        const struct ss_usb_camera_mode mode = {SS_USB_FRAME_MJPEG, WIDTH, HEIGHT, 30};
        struct ss_usb_camera_mode chosen;
        if (ss_usb_camera_select(&mode, &chosen) != 1) return -15;
    }
    while (ss_counter_ticks() / 24 < until_us) {
        uint64_t seen = ss_usb_generation();
        struct ss_usb_camera_frame frame;
        int got = ss_usb_camera_acquire(&frame);
        if (got == 0 || (got == SS_USB_NO_DEVICE && !last->sequence)) {
            ss_usb_wait_since(seen, until_us);
            continue;
        }
        if (got != 1) return -16;
        const uint64_t received = ss_counter_ticks();
        int valid = frame.width == WIDTH && frame.height == HEIGHT && frame.format == SS_USB_FRAME_MJPEG &&
                    frame.sequence > last->sequence && frame.completed_us > last->completed_us &&
                    frame.completed_us <= received / 24 && frame.no_slot_drops >= last->dropped;
        if (valid && frame.completed_us >= from_us && frame.completed_us < until_us)
            valid = ss_usb_camera_copy(&frame, (uint8_t *)source + YU12, JPEG_LIMIT);
        if (ss_usb_camera_release(frame.token) != 1) return -17;
        if (!valid) return -18;
        if (frame.completed_us < from_us) continue;
        if (frame.completed_us >= until_us) return 0;
        pictures[0].input_bytes = (uint32_t)frame.bytes;
        *last = (struct capture){frame.sequence, frame.completed_us, frame.no_slot_drops, received};
        return 1;
    }
    return 0;
}

int vision_frame(unsigned index, uint8_t *dst, uint64_t *decoded_at, uint64_t *scaled_at)
{
    struct ss_video_decode_done decoded;
    struct ss_g2d_done done;
    if (index >= 2 || !dst || !decoded_at || !scaled_at) return -6;
    if (ss_video_decode_jpeg_until(&pictures[index], &decoded, deadline()) != 1) return -7;
    *decoded_at = ss_counter_ticks();
    if (decoded.magic != SS_VIDEO_DECODE_DONE_MAGIC || decoded.bytes != sizeof(decoded) ||
        decoded.width != WIDTH || decoded.height != HEIGHT || decoded.output_bytes != YU12) return -8;
    if (ss_g2d_run_until(&convert, &done, deadline()) != 1) return -9;
    *scaled_at = ss_counter_ticks();

    /* G2D has returned CPU ownership. Use each full-range code as one UINT8 input. */
    const uint32_t *pixels = argb;
    for (unsigned i = 0; i < PIXELS; ++i) {
        uint32_t pixel = pixels[i];
        dst[i] = (uint8_t)(pixel >> 16);
        dst[PIXELS + i] = (uint8_t)(pixel >> 8);
        dst[2 * PIXELS + i] = (uint8_t)pixel;
    }
    return 1;
}

int vision_close(uint64_t *drops)
{
    int result = 1;
#ifndef SUNSTONE_OMIT_CAMERA
    if (csi.ops) {
        /* Close stops the stream before reading the final DMA counters. */
        struct ss_csi_camera_info info;
        if (ss_csi_camera_close() != 1 || ss_csi_camera_info(&info) != 1) result = -25;
        else *drops = info.dropped;
    }
#else
    (void)drops;
#endif
    struct ss_g2d_closed closed;
    int decoder = decoder_attempted ? ss_video_decode_close() : 1;
    int mixer = mixer_attempted ? ss_g2d_close(&closed) : 1;
    /* Keep both allocations if either owner could still be using them. */
    if (decoder != 1 || mixer != 1) return decoder != 1 ? -10 : -11;
    if (argb && ss_memory_release(argb) != SS_MEMORY_OK) result = -12;
    if (source && ss_memory_release(source) != SS_MEMORY_OK) result = -13;
    return result;
}
