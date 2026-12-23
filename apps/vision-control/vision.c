#include "vision.h"
#include "input.h"
#include "sunstone_app.h"
#include "sunstone_g2d.h"
#include "sunstone_video_decode.h"

enum {
    WIDTH = 1920, HEIGHT = 1080, LUMA = WIDTH * HEIGHT, YU12 = LUMA * 3 / 2,
    JPEG_LIMIT = 2 * LUMA, PIXELS = VISION_SIDE * VISION_SIDE,
    /* A fourfold reduction keeps one filter phase and drops no rows before scaling. */
    CROP = 4 * VISION_SIDE
};

static void *source, *argb;
static int mixer_attempted, decoder_attempted;
static struct ss_video_decode_jpeg pictures[2];
static struct ss_g2d_job convert;

static uint64_t deadline(void)
{
    return ss_counter_ticks() / 24 + 250000;
}

int vision_open(void)
{
    static const char *const paths[] = {"/input/jpeg", "/input/jpeg2"};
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
    if (ss_memory_acquire(total, rw, &source) != SS_MEMORY_OK ||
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

int vision_frame(unsigned index, uint8_t *dst, uint64_t *decoded_at, uint64_t *scaled_at)
{
    struct ss_video_decode_done decoded;
    struct ss_g2d_done done;
    if (index >= 2 || !dst || !decoded_at || !scaled_at) return -6;
    if (ss_video_decode_jpeg_result_until(&pictures[index], &decoded, deadline()) != 1) return -7;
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

int vision_close(void)
{
    struct ss_g2d_closed closed;
    int decoder = decoder_attempted ? ss_video_decode_close() : 1;
    int mixer = mixer_attempted ? ss_g2d_close(&closed) : 1;
    /* Keep both allocations if either owner could still be using them. */
    if (decoder != 1 || mixer != 1) return decoder != 1 ? -10 : -11;
    int result = 1;
    if (argb && ss_memory_release(argb) != SS_MEMORY_OK) result = -12;
    if (source && ss_memory_release(source) != SS_MEMORY_OK) result = -13;
    return result;
}
