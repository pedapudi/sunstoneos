/* g2d-check: the G2D board check on the SunstoneOS interface (include/sunstone_g2d.h, docs/g2d-os.md). It opens the
 * engine, which powers, clocks and resets it and reads its identity; runs two copies from the memory "source"
 * into the memory "surface", both taken with ss_memory_acquire, the first converting ARGB8888 to BGRA8888 and the second
 * unconverted into a rectangle that overlaps the first; closes the engine; and returns the open, run and close records
 * with the CRC-32 of both surfaces before and after. The geometry, both rectangles and both surfaces' contents all
 * come from one seed, from which apps/g2d-check/host.py computes the expected CRC-32 values and decodes the result.
 * With /input/yu12 the same record carries two BT.601 full-range conversions instead.
 * With /input/nv12 scale a padded 1080p frame to 480 by 270.
 * With /input/jpeg return a webcam replay and its 480 by 270 conversion.
 * Add /input/jpeg2 to alternate the two frames across a decoder restart. */
#include "sunstone_app.h"
#include "sunstone_g2d.h"
#include "sunstone_video_decode.h"
#include <string.h>

void g2d_check_main(void);
void g2d_check_init(void);

#define G2D_CHECK_MAGIC UINT32_C(0x4b433247) /* "G2CK" */
#define G2D_CHECK_SEED UINT32_C(0xbb67ae85)
#define G2D_CHECK_OPS 2u
enum {G2D_CHECK_OPENED = 1, G2D_CHECK_REFUSED = 2, G2D_CHECK_CLOSE_FAILED = 3, G2D_CHECK_RUN_FAILED = 4,
      G2D_CHECK_NO_SURFACE = 5};
/* One operation: its rectangle and formats, its result, and six output words after it: the rectangle's first and
 * last pixels, the pixel before the first (or the row's last padding word when the rectangle starts at x 0), the
 * first row's padding word after the last pixel, and the output at the first source pixel (in row order within the
 * rectangle) whose alpha byte is 0 and at the first whose alpha byte is 0xff. transparent and opaque are those two
 * pixels' indices within the rectangle, all ones when the rectangle has none. */
struct g2d_check_op {
    uint32_t result, sx, sy, dx, dy, w, h, format, output_format, transparent, opaque, reserved;
    uint32_t sample[6];
    struct ss_g2d_done done;
};
struct g2d_check_plan {
    uint32_t seed, width, height, stride, output_crc, source_crc, output_before_crc, source_before_crc;
};
struct g2d_check_result {
    uint32_t magic, stage, status, open_result, close_result, fault_step, fault_value, reserved;
    struct ss_g2d_info info;
    struct ss_g2d_closed closed;
    struct g2d_check_plan plan;
    struct g2d_check_op op[G2D_CHECK_OPS];
};
/* Replay the 1080p webcam mode. The input limit is the camera's maximum
 * frame buffer. Keep the decoder output in place for G2D's read-only map.
 * Return the JPEG too so the host can decode the same frame independently. */
enum {
    WIDTH = 1920, HEIGHT = 1080, Y_SIZE = WIDTH * HEIGHT, JPEG_MAX = Y_SIZE * 2,
    YU12_SIZE = Y_SIZE * 3 / 2, GUARD = 64,
    Y_PITCH = WIDTH + 64, UV_PITCH = WIDTH + 128, NV12_SIZE = HEIGHT * Y_PITCH + HEIGHT / 2 * UV_PITCH,
    OW = WIDTH / 4, OH = HEIGHT / 4, PITCH = OW * 4 + 64, RGB_SIZE = (OH + 2) * PITCH
};
struct replay_report {
    uint32_t magic, input_bytes, input_crc, planes_crc;
    int32_t opened, decoded, closed, g2d_opened, converted, g2d_closed;
    uint32_t fault, value, g2d_fault, g2d_value;
    uint64_t start, returned;
    struct ss_video_decode_done picture;
    struct ss_g2d_done done;
};
struct replay_frame {
    struct replay_report report;
    _Alignas(64) uint8_t before[GUARD];
    /* Source planes, trailing guard, bordered RGB, then any compressed input. */
    uint8_t planes[];
};
_Static_assert(sizeof(struct replay_report) == 400 && offsetof(struct replay_frame, before) == 448 &&
               sizeof(struct replay_frame) == 512 && offsetof(struct replay_frame, planes) == 512, "host.py layout");
_Static_assert(NV12_SIZE <= YU12_SIZE + JPEG_MAX, "NV12 fits the replay result");
const uint32_t ss_result_bytes = sizeof(struct replay_frame) + YU12_SIZE + GUARD + RGB_SIZE + JPEG_MAX;

static uint32_t next(uint32_t *x)
{
    uint32_t v = *x;
    v ^= v << 13; v ^= v >> 17; v ^= v << 5;
    return *x = v;
}
/* CRC-32 (IEEE 802.3, reflected, as zlib.crc32), one table lookup per byte. */
static uint32_t crc32(const uint8_t *p, size_t n)
{
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (unsigned k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 255] ^ (c >> 8);
    return c ^ 0xffffffffu;
}

/* Geometry and both rectangles from the seed (host.py repeats this sequence). The surfaces' rows carry 64 bytes of
 * padding, which the copies must leave alone. Operation 1 converts ARGB8888 (0) to BGRA8888 (3); operation 2 copies
 * ARGB8888 unconverted. */
static void plan(struct g2d_check_result *r, uint32_t *x)
{
    r->plan.width = 320 + next(x) % 321;     /* 320..640 */
    r->plan.height = 180 + next(x) % 181;    /* 180..360 */
    r->plan.stride = r->plan.width * 4 + 64;
    for (unsigned k = 0; k < G2D_CHECK_OPS; ++k) {
        struct g2d_check_op *o = &r->op[k];
        o->w = 1 + next(x) % r->plan.width;
        o->h = 1 + next(x) % r->plan.height;
        o->sx = next(x) % (r->plan.width - o->w + 1);
        o->sy = next(x) % (r->plan.height - o->h + 1);
        o->dx = next(x) % (r->plan.width - o->w + 1);
        o->dy = next(x) % (r->plan.height - o->h + 1);
        o->format = 0;
        o->output_format = k == 0 ? 3 : 0;
    }
}
/* The index, in row order within the copy's source rectangle, of the first ARGB8888 pixel whose alpha byte is alpha;
 * all ones when there is none. */
static uint32_t find_alpha(const uint8_t *source, uint32_t stride, const struct g2d_check_op *o, uint32_t alpha)
{
    for (uint32_t i = 0; i < o->w * o->h; ++i) {
        uint32_t v;
        memcpy(&v, source + (size_t)(o->sy + i / o->w) * stride + (size_t)(o->sx + i % o->w) * 4, 4);
        if (v >> 24 == alpha) return i;
    }
    return UINT32_MAX;
}
/* Memory for a surface, which the CPU fills and reads and the engine reads or writes; null when none is free. */
static uint8_t *surface_memory(size_t bytes, unsigned access)
{
    void *base = NULL;
    return ss_memory_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE | access, &base) == SS_MEMORY_OK ? base : NULL;
}

/* The webcam's quarter-second owner bound leaves progress time even on
 * failure. Measure the hardware stages separately from diagnostic CRCs. */
static uint64_t deadline(void)
{
    ss_progress();
    return ss_counter_ticks() / 24 + 250000;
}

static void read_input(const char *name, uint8_t *dst, size_t bytes)
{
    int fd = ss_file_open(name, SS_FILE_READ);
    if (fd < 0) ss_fail(4);
    long n = ss_file_read(fd, 0, dst, bytes);
    if (ss_file_close(fd) || n != (long)bytes) ss_fail(5);
}

static int decode_picture(const struct ss_video_decode_jpeg *frame, struct replay_report *r, struct ss_g2d_job *convert)
{
    r->start = ss_counter_ticks();
    r->decoded = ss_video_decode_jpeg_until(frame, &r->picture, deadline());
    r->returned = ss_counter_ticks();
    const struct ss_video_decode_done *p = &r->picture;
    struct ss_video_yu12 view;
    if (r->decoded != 1 || !ss_video_decode_jpeg_view(frame, p, &view) ||
        view.width != WIDTH || view.height != HEIGHT || (p->status & UINT32_C(0x18000f)) != 1 ||
        r->start > p->trigger_ticks || p->trigger_ticks >= p->irq_ticks ||
        p->irq_ticks > p->done_ticks || p->done_ticks > r->returned) return 0;
    convert->source = (struct ss_g2d_surface){
        .base = view.base, .offset = view.offset, .format = SS_G2D_FORMAT_YU12,
        .width = view.width, .height = view.height, .stride = view.width,
        .chroma_offset = view.chroma_offset, .chroma_stride = view.chroma_stride};
    return 1;
}

/* A second input selects two sessions, each one second of 30 fps camera
 * work. Open and close results belong to the frames at the boundaries. */
enum { SESSION = 30, FRAMES = SESSION * 2 };
struct replay_item {
    struct replay_report job;
    uint64_t converted_at;
    uint32_t rgb_crc, reserved;
};
struct replay_result {
    uint32_t magic, completed;
    uint64_t start, end;
    struct {
        uint64_t start, end;
        uint32_t bytes;
        int32_t status;
        uint32_t step, value, yu12_crc, rgb_crc;
    } truncated;
    struct replay_item item[FRAMES];
};
_Static_assert(sizeof(struct replay_item) == 416 && offsetof(struct replay_result, item) == 64,
               "host.py replay layout");

/* Both guarded spans start and end on cache lines. Consume a word at a
 * time on the A55, especially for uncached RGB. */
static uint32_t frame_crc(const uint8_t *base, size_t bytes)
{
#ifdef __aarch64__
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < bytes; i += 8) {
        uint64_t word;
        __builtin_memcpy(&word, __builtin_assume_aligned(base + i, 8), 8);
        __asm__(".arch_extension crc\n crc32x %w0, %w0, %x1" : "+r"(crc) : "r"(word));
    }
    return ~crc;
#else
    return crc32(base, bytes);
#endif
}

static void repeat_frames(struct replay_frame *f, uint8_t *out, struct ss_video_decode_jpeg frame,
                          uint32_t second, struct ss_g2d_job *convert)
{
    static struct replay_result result;
    result.magic = UINT32_C(0x334a3247);
    const uint32_t first = frame.input_bytes;
    const uint8_t *planes = (const uint8_t *)f + offsetof(struct replay_frame, before);
    const size_t guarded = GUARD + YU12_SIZE + GUARD;
    const uint64_t input = frame.input_offset;
    const uint8_t *jpeg = (const uint8_t *)f + input;
    struct ss_g2d_info info;
    struct ss_g2d_closed closed;
    struct replay_report *r = &result.item[0].job;
    result.start = ss_counter_ticks();
    r->g2d_opened = ss_g2d_open_until(&info, deadline());
    if (r->g2d_opened == 1) {
        for (unsigned i = 0; i < FRAMES; ++i) {
            struct replay_item *item = &result.item[i];
            r = &item->job;
            if (i % SESSION == 0) {
                r->opened = ss_video_decode_open_until(deadline());
                if (r->opened != 1) break;
            }
            const uint32_t offset = (i & 1) ? first : 0;
            frame.input_offset = input + offset;
            frame.input_bytes = r->input_bytes = (i & 1) ? second : first;
            if (i == 1) {
                /* Leave a lone FF at the end of the second scan. The parser
                 * must refuse it before VE0 starts, with both engines open. */
                if (second < 2 || jpeg[first + second - 2] != 0xff || jpeg[first + second - 1] != 0xd9) break;
                struct ss_video_decode_done answer = result.item[0].job.picture;
                result.truncated.bytes = --frame.input_bytes;
                result.truncated.start = ss_counter_ticks();
                result.truncated.status = ss_video_decode_jpeg_until(&frame, &answer, deadline());
                result.truncated.end = ss_counter_ticks();
                if (result.truncated.status != -1 ||
                    ss_video_decode_fault(&result.truncated.step, &result.truncated.value) != 1 ||
                    memcmp(&answer, &result.item[0].job.picture, sizeof(answer))) break;
                result.truncated.yu12_crc = frame_crc(planes, guarded);
                result.truncated.rgb_crc = frame_crc(out, RGB_SIZE);
                if (result.truncated.yu12_crc != result.item[0].job.planes_crc ||
                    result.truncated.rgb_crc != result.item[0].rgb_crc) break;
                frame.input_bytes = second;
            }
            if (!decode_picture(&frame, r, convert)) break;
            if (i == 1 && ss_video_decode_fault(&r->fault, &r->value) != 0) break;
            r->converted = ss_g2d_run_until(convert, &r->done, deadline());
            item->converted_at = ss_counter_ticks();
            if (r->converted != 1) break;
            /* Both services have published completion. Include both YU12
             * guards and every RGB border byte before recycling the spans. */
            r->input_crc = crc32(jpeg + offset, frame.input_bytes);
            r->planes_crc = frame_crc(planes, guarded);
            item->rgb_crc = frame_crc(out, RGB_SIZE);
            ++result.completed;
            if (result.completed % SESSION == 0) {
                ss_progress();
                r->closed = ss_video_decode_close();
                if (r->closed != 1) break;
            }
        }
        if (result.completed != FRAMES && !r->closed) {
            ss_progress();
            r->closed = ss_video_decode_close();
        }
        (void)ss_video_decode_fault(&r->fault, &r->value);
    }
    ss_progress();
    r->g2d_closed = ss_g2d_close(&closed);
    (void)ss_g2d_fault(&r->g2d_fault, &r->g2d_value);
    result.end = ss_counter_ticks();
    ss_finish(&result, sizeof(result));
}

static void replay(uint64_t bytes, int nv12)
{
    uint64_t second = 0;
    int directory;
    if (nv12) {
        if (bytes != NV12_SIZE) ss_fail(2);
    } else {
        if (!ss_file_stat("/input/jpeg2", &second, &directory)) {
            if (directory || !second) ss_fail(2);
        } else second = 0;
        if (!bytes || bytes > JPEG_MAX || second > JPEG_MAX - bytes) ss_fail(2);
    }

    const size_t plane_bytes = nv12 ? NV12_SIZE : YU12_SIZE;
    const size_t input_offset = sizeof(struct replay_frame) + plane_bytes + GUARD + RGB_SIZE;
    const size_t total = input_offset + (nv12 ? 0 : bytes + second);
    struct replay_frame *f = (void *)surface_memory(total, 0);
    uint8_t *out = surface_memory(RGB_SIZE, SS_MEMORY_UNCACHED);
    if (!f || !out) ss_fail(3);
    uint8_t *rgb = f->planes + plane_bytes + GUARD;
    uint8_t *input = nv12 ? f->planes : rgb + RGB_SIZE;
    read_input(nv12 ? "/input/nv12" : "/input/jpeg", input, bytes);
    if (second) read_input("/input/jpeg2", input + bytes, second);
    memset(f->before, 0xa5, GUARD);
    memset(f->planes + plane_bytes, 0xa5, GUARD);
    memset(out, 0x5a, RGB_SIZE);
    const uint64_t ready = ss_counter_ticks() + UINT64_C(48000000);
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_counter_ticks() >= ready) ss_fail(6);
        ss_progress();
        ss_wait_until(ss_counter_ticks() / 24 + 1000);
    }

    struct ss_g2d_job convert = {
        .op = SS_G2D_CONVERT, .csc = SS_G2D_CSC_BT601_FULL, .w = WIDTH, .h = HEIGHT, .ow = OW, .oh = OH,
        .output = {.base = (uintptr_t)out, .width = PITCH / 4, .height = OH + 2, .stride = PITCH},
        .dx = 8, .dy = 1};
    struct replay_report r = {.input_bytes = (uint32_t)bytes};
    if (nv12) {
        r.magic = UINT32_C(0x314e3247); /* G2N1 */
        convert.source = (struct ss_g2d_surface){
            .base = (uintptr_t)f, .offset = sizeof(*f), .format = SS_G2D_FORMAT_NV12,
            .width = WIDTH, .height = HEIGHT, .stride = Y_PITCH,
            .chroma_offset = sizeof(*f) + HEIGHT * Y_PITCH, .chroma_stride = UV_PITCH};
    } else {
        const struct ss_video_decode_jpeg frame = {
            .input_base = (uintptr_t)f, .input_offset = input_offset, .input_bytes = (uint32_t)bytes,
            .output_base = (uintptr_t)f, .output_offset = sizeof(*f), .output_bytes = YU12_SIZE};
        if (second) repeat_frames(f, out, frame, (uint32_t)second, &convert);
        r.magic = UINT32_C(0x314a3247);
        r.input_crc = crc32(input, bytes);
        r.opened = ss_video_decode_open_until(deadline());
        int valid = r.opened == 1 && decode_picture(&frame, &r, &convert);
        (void)ss_video_decode_fault(&r.fault, &r.value);
        ss_progress();
        r.closed = ss_video_decode_close();
        if (!valid || r.closed != 1) ss_finish(&r, sizeof(r));
    }
    r.planes_crc = crc32(f->planes, plane_bytes);
    struct ss_g2d_info info;
    struct ss_g2d_closed closed;
    r.g2d_opened = ss_g2d_open_until(&info, deadline());
    if (r.g2d_opened == 1) r.converted = ss_g2d_run_until(&convert, &r.done, deadline());
    (void)ss_g2d_fault(&r.g2d_fault, &r.g2d_value);
    ss_progress();
    r.g2d_closed = ss_g2d_close(&closed);
    /* Only return the surfaces on confirmed completion and close. */
    if (r.converted != 1 || r.g2d_closed != 1) ss_finish(&r, sizeof(r));
    f->report = r;
    memcpy(rgb, out, RGB_SIZE);
    ss_finish(f, total);
}

/* Two flat 128 by 128 frames isolate Cb/Cr order from the chroma filter.
 * Record the output dimensions in w,h. Leave a border on every side. */
enum { SIDE = 128, Y_BYTES = SIDE * SIDE, FRAME_BYTES = Y_BYTES * 3 / 2 };
static void yu12_plan(struct g2d_check_result *r, uint8_t *source, uint8_t *surface, size_t bytes)
{
    memset(source, 0xa5, bytes);
    memset(surface, 0x5a, bytes);
    for (unsigned k = 0; k < G2D_CHECK_OPS; ++k) {
        uint8_t *p = source + k * FRAME_BYTES;
        memset(p, k ? 168 : 88, Y_BYTES);
        memset(p + Y_BYTES, k ? 160 : 96, Y_BYTES / 4);
        memset(p + Y_BYTES + Y_BYTES / 4, k ? 96 : 160, Y_BYTES / 4);
        r->op[k] = (struct g2d_check_op){.dx = k ? 152 : 8, .dy = 8,
            .w = SIDE >> k, .h = SIDE >> k, .format = SS_G2D_FORMAT_YU12};
    }
}

void g2d_check_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}
void g2d_check_main(void)
{
    static struct g2d_check_result result;
    result.magic = G2D_CHECK_MAGIC;
    int directory;
    uint64_t bytes_in;
    if (!ss_file_stat("/input/nv12", &bytes_in, &directory) && !directory) replay(bytes_in, 1);
    if (!ss_file_stat("/input/jpeg", &bytes_in, &directory) && !directory) replay(bytes_in, 0);
    const int planar = ss_file_stat("/input/yu12", NULL, &directory) == 0 && !directory;
    result.stage = planar ? 11 : 3;
    uint32_t x = G2D_CHECK_SEED;
    if (planar)
        result.plan = (struct g2d_check_plan){.width = 224, .height = 192, .stride = 224 * 4 + 64};
    else {
        result.plan.seed = G2D_CHECK_SEED;
        plan(&result, &x);
    }
    const size_t bytes = (size_t)result.plan.stride * result.plan.height;
    /* Cache maintenance covers the requested rectangle only. Uncached guards
     * let the CRC detect writes outside it even on a separate cache line. */
    const unsigned access = planar ? SS_MEMORY_UNCACHED : 0;
    uint8_t *source = surface_memory(bytes, access), *surface = surface_memory(bytes, access);
    if (!source || !surface) {
        result.status = G2D_CHECK_NO_SURFACE;
        ss_finish(&result, sizeof(result));
        return;
    }
    if (planar) {
        yu12_plan(&result, source, surface, bytes);
    } else for (unsigned k = 0; k < 2; ++k) {
        /* Continue the seed sequence through both surfaces, including padding. */
        uint8_t *p = k ? surface : source;
        for (size_t i = 0; i < bytes; i += 4) {
            const uint32_t v = next(&x);
            memcpy(p + i, &v, 4);
        }
    }
    result.plan.source_before_crc = crc32(source, bytes);
    result.plan.output_before_crc = crc32(surface, bytes);
    result.open_result = (uint32_t)ss_g2d_open(&result.info);
    if ((int)result.open_result != 1) {
        result.status = G2D_CHECK_REFUSED;
        (void)ss_g2d_fault(&result.fault_step, &result.fault_value);
        ss_finish(&result, sizeof(result));
        return;
    }
    const uint32_t width = result.plan.width, height = result.plan.height, stride = result.plan.stride;
    int failed = 0;
    for (unsigned k = 0; k < G2D_CHECK_OPS && !failed; ++k) {
        struct g2d_check_op *o = &result.op[k];
        struct ss_g2d_job job = {.op = SS_G2D_BLIT,
            .source = {.base = (uintptr_t)source, .format = o->format, .width = width, .height = height,
                       .stride = stride},
            .output = {.base = (uintptr_t)surface, .format = o->output_format, .width = width, .height = height,
                       .stride = stride},
            .sx = o->sx, .sy = o->sy, .dx = o->dx, .dy = o->dy, .w = o->w, .h = o->h};
        if (planar) {
            job.op = SS_G2D_CONVERT;
            job.source = (struct ss_g2d_surface){.base = (uintptr_t)source, .format = o->format,
                .offset = k * FRAME_BYTES, .width = SIDE, .height = SIDE, .stride = SIDE,
                .chroma_offset = k * FRAME_BYTES + Y_BYTES, .chroma_stride = SIDE / 2};
            job.ow = o->w;
            job.oh = o->h;
            job.w = job.h = SIDE;
            job.csc = SS_G2D_CSC_BT601_FULL;
        }
        o->result = (uint32_t)ss_g2d_run(&job, &o->done);
        if ((int)o->result != 1) {
            failed = 1;
            (void)ss_g2d_fault(&result.fault_step, &result.fault_value);
            break;
        }
        const size_t first = (size_t)o->dy * stride + (size_t)o->dx * 4;
        const size_t last = (size_t)(o->dy + o->h - 1) * stride + (size_t)(o->dx + o->w - 1) * 4;
        const size_t pad = (size_t)o->dy * stride + (size_t)width * 4;
        memcpy(&o->sample[0], surface + first, 4);
        memcpy(&o->sample[1], surface + last, 4);
        memcpy(&o->sample[2], surface + (o->dx ? first - 4 : (size_t)o->dy * stride + stride - 4), 4);
        memcpy(&o->sample[3], surface + pad, 4);
        if (planar) {
            memcpy(&o->sample[4], surface + first + (o->h / 2) * stride + (o->w / 2) * 4, 4);
            o->sample[5] = crc32(surface, bytes);
            continue;
        }
        o->transparent = find_alpha(source, stride, o, 0);
        o->opaque = find_alpha(source, stride, o, 0xff);
        const uint32_t pick[2] = {o->transparent, o->opaque};
        for (unsigned n = 0; n < 2; ++n)
            if (pick[n] != UINT32_MAX)
                memcpy(&o->sample[4 + n], surface + (size_t)(o->dy + pick[n] / o->w) * stride +
                       (size_t)(o->dx + pick[n] % o->w) * 4, 4);
    }
    if (!failed) {
        result.plan.output_crc = crc32(surface, bytes);
        result.plan.source_crc = crc32(source, bytes);
    }
    result.close_result = (uint32_t)ss_g2d_close(&result.closed);
    result.status = failed ? G2D_CHECK_RUN_FAILED :
                    (int)result.close_result == 1 ? G2D_CHECK_OPENED : G2D_CHECK_CLOSE_FAILED;
    if (!failed) (void)ss_g2d_fault(&result.fault_step, &result.fault_value);
    ss_finish(&result, sizeof(result));
}
