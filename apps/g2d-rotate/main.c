/* Compare rotations and flips with a mixer blit of the same ARGB8888 crop.
 * The decoder reconstructs both padded surfaces from the seed. */
#include "sunstone_app.h"
#include "sunstone_g2d.h"
#include <string.h>

void g2d_rotate_main(void);
void g2d_rotate_init(void);

#define G2D_ROTATE_MAGIC UINT32_C(0x52543247) /* "G2TR" */
#define G2D_ROTATE_SEED UINT32_C(0x3c6ef372)
#define G2D_ROTATE_OPS 10u
#define G2D_ROTATE_WIDTH 400u
#define G2D_ROTATE_HEIGHT 260u
/* A multiple of 8 bytes, as the rotate module's output pitch must be. */
#define G2D_ROTATE_STRIDE (G2D_ROTATE_WIDTH * 4u + 64u)
#define G2D_ROTATE_SX 24u
#define G2D_ROTATE_SY 16u
#define G2D_ROTATE_W 96u
#define G2D_ROTATE_H 40u
enum {G2D_ROTATE_DONE = 1, G2D_ROTATE_REFUSED = 2, G2D_ROTATE_CLOSE_FAILED = 3, G2D_ROTATE_RUN_FAILED = 4,
      G2D_ROTATE_NO_SURFACE = 5};
/* Keep the four baseline rectangles. At zero degrees the flip axes
 * are unambiguous. The blit switches the shared interrupt to the mixer
 * and the next flip switches it back to the rotator. */
static const struct { uint32_t op, degrees, flip, dx, dy; } plan[G2D_ROTATE_OPS] = {
    {SS_G2D_ROTATE, 0, 0, 150, 52},
    {SS_G2D_ROTATE, 180, 0, 150, 100},
    {SS_G2D_ROTATE, 90, 0, 260, 52},
    {SS_G2D_ROTATE, 270, 0, 310, 52},
    {SS_G2D_ROTATE, 0, SS_G2D_FLIP_H, 150, 150},
    {SS_G2D_BLIT, 0, 0, 150, 200},
    {SS_G2D_ROTATE, 0, SS_G2D_FLIP_V, 260, 150},
    {SS_G2D_ROTATE, 0, SS_G2D_FLIP_H | SS_G2D_FLIP_V, 260, 200},
    /* G2D_ROT_90_H and G2D_ROT_90_V in sunxi-g2d.h. */
    {SS_G2D_ROTATE, 90, SS_G2D_FLIP_H, 24, 52},
    {SS_G2D_ROTATE, 90, SS_G2D_FLIP_V, 80, 52},
};
struct g2d_rotate_op {
    uint32_t result, degrees, flip, sx, sy, dx, dy, w, h, rect_crc;
    uint32_t sample[5];
    uint32_t op;
    struct ss_g2d_done done;
};
struct g2d_rotate_plan {
    uint32_t seed, width, height, stride, output_crc, source_crc, output_before_crc, source_before_crc;
};
struct g2d_rotate_result {
    uint32_t magic, stage, status, open_result, close_result, fault_step, fault_value, reserved;
    struct ss_g2d_info info;
    struct ss_g2d_closed closed;
    struct g2d_rotate_plan plan;
    struct g2d_rotate_op op[G2D_ROTATE_OPS];
    uint32_t mismatches[G2D_ROTATE_OPS]; /* Flip in output coordinates. */
    uint32_t input_axis_mismatches[2];   /* Flip before the final two turns. */
    int32_t source_release, output_release;
};
/* The result is larger than the OS's fixed 48-byte record. */
const uint32_t ss_result_bytes = sizeof(struct g2d_rotate_result);
_Static_assert(G2D_ROTATE_STRIDE % 8u == 0, "the output pitch is a multiple of 8 bytes");

static uint32_t next(uint32_t *x)
{
    uint32_t v = *x;
    v ^= v << 13; v ^= v >> 17; v ^= v << 5;
    return *x = v;
}
/* CRC-32 (IEEE 802.3, reflected, as zlib.crc32), continued from crc. */
static uint32_t crc32(uint32_t crc, const uint8_t *p, size_t n)
{
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (unsigned k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    uint32_t c = crc ^ 0xffffffffu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 255] ^ (c >> 8);
    return c ^ 0xffffffffu;
}
/* Memory the CPU fills and reads and the engine reads or writes, taken with ss_memory_acquire; null when none is free. */
static uint8_t *surface_memory(size_t bytes)
{
    void *base = NULL;
    return ss_memory_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &base) == SS_MEMORY_OK ? base : NULL;
}
static uint32_t word(const uint8_t *surface, uint32_t x, uint32_t y)
{
    uint32_t v;
    memcpy(&v, surface + (size_t)y * G2D_ROTATE_STRIDE + (size_t)x * 4, 4);
    return v;
}

void g2d_rotate_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}
void g2d_rotate_main(void)
{
    static struct g2d_rotate_result result;
    result.magic = G2D_ROTATE_MAGIC;
    result.stage = 16;
    result.source_release = result.output_release = INT32_MIN;
    result.plan = (struct g2d_rotate_plan){.seed = G2D_ROTATE_SEED, .width = G2D_ROTATE_WIDTH,
                                           .height = G2D_ROTATE_HEIGHT, .stride = G2D_ROTATE_STRIDE};
    const size_t bytes = (size_t)G2D_ROTATE_STRIDE * G2D_ROTATE_HEIGHT;
    uint8_t *source = surface_memory(bytes), *surface = surface_memory(bytes);
    if (!source || !surface) {
        result.status = G2D_ROTATE_NO_SURFACE;
        goto release;
    }
    /* The source, then the output's background: the seed's sequence, one word per 4 bytes, padding included. */
    uint32_t state = G2D_ROTATE_SEED;
    for (unsigned k = 0; k < 2; ++k) {
        uint8_t *p = k ? surface : source;
        for (size_t i = 0; i < bytes; i += 4) {
            const uint32_t v = next(&state);
            memcpy(p + i, &v, 4);
        }
    }
    result.plan.source_before_crc = crc32(0, source, bytes);
    result.plan.output_before_crc = crc32(0, surface, bytes);
    result.open_result = (uint32_t)ss_g2d_open(&result.info);
    if ((int)result.open_result != 1) {
        result.status = G2D_ROTATE_REFUSED;
        (void)ss_g2d_fault(&result.fault_step, &result.fault_value);
        goto release;
    }
    int failed = 0;
    for (unsigned k = 0; k < G2D_ROTATE_OPS; ++k) {
        struct g2d_rotate_op *o = &result.op[k];
        *o = (struct g2d_rotate_op){.op = plan[k].op, .degrees = plan[k].degrees, .flip = plan[k].flip,
            .sx = G2D_ROTATE_SX, .sy = G2D_ROTATE_SY,
            .dx = plan[k].dx, .dy = plan[k].dy, .w = G2D_ROTATE_W, .h = G2D_ROTATE_H};
        const struct ss_g2d_job job = {.op = o->op,
            .source = {.base = (uintptr_t)source, .width = G2D_ROTATE_WIDTH, .height = G2D_ROTATE_HEIGHT,
                       .stride = G2D_ROTATE_STRIDE},
            .output = {.base = (uintptr_t)surface, .width = G2D_ROTATE_WIDTH, .height = G2D_ROTATE_HEIGHT,
                       .stride = G2D_ROTATE_STRIDE},
            .sx = o->sx, .sy = o->sy, .dx = o->dx, .dy = o->dy, .w = o->w, .h = o->h, .degrees = o->degrees,
            .flip = o->flip};
        /* g2d_wait_cmd_finish allows 100 ms per job. The counter runs at 24 MHz. */
        o->result = (uint32_t)ss_g2d_run_until(&job, &o->done, ss_counter_ticks() / 24 + 100000);
        if ((int)o->result != 1) {
            failed = 1;
            (void)ss_g2d_fault(&result.fault_step, &result.fault_value);
            break; /* A failed call does not prove DMA has stopped. */
        }
        const int swap = o->degrees == 90 || o->degrees == 270;
        const uint32_t ow = swap ? o->h : o->w, oh = swap ? o->w : o->h;
        const uint8_t *first = surface + (size_t)o->dy * G2D_ROTATE_STRIDE + (size_t)o->dx * 4;
        uint32_t c = 0;
        for (uint32_t y = 0; y < oh; ++y) c = crc32(c, first + (size_t)y * G2D_ROTATE_STRIDE, (size_t)ow * 4);
        o->rect_crc = c;
        /* A clockwise quarter turn maps (x,y) to (h-1-y,x). A horizontal
         * flip in output coordinates then cancels the column reversal.
         * Flipping the input instead reverses the row as well. Vertical
         * flips exchange these two cases. Compare both on every pixel. */
        const int reverse_x = (o->degrees == 90 || o->degrees == 180) != !!(o->flip & SS_G2D_FLIP_H);
        const int reverse_y = (o->degrees == 270 || o->degrees == 180) != !!(o->flip & SS_G2D_FLIP_V);
        for (uint32_t y = 0; y < o->h; ++y)
            for (uint32_t x = 0; x < o->w; ++x) {
                uint32_t v = word(source, o->sx + x, o->sy + y);
                if (o->op == SS_G2D_BLIT && !(v >> 24)) v = 0;
                uint32_t col = swap ? y : x, row = swap ? x : y;
                if (reverse_x) col = ow - 1 - col;
                if (reverse_y) row = oh - 1 - row;
                result.mismatches[k] += word(surface, o->dx + col, o->dy + row) != v;
                if (k >= G2D_ROTATE_OPS - 2)
                    result.input_axis_mismatches[k - (G2D_ROTATE_OPS - 2)] +=
                        word(surface, o->dx + ow - 1 - col, o->dy + oh - 1 - row) != v;
            }
        o->sample[0] = word(surface, o->dx, o->dy);
        o->sample[1] = word(surface, o->dx + ow - 1, o->dy);
        o->sample[2] = word(surface, o->dx, o->dy + oh - 1);
        o->sample[3] = word(surface, o->dx + ow - 1, o->dy + oh - 1);
        o->sample[4] = word(surface, o->dx - 1, o->dy);
    }
    if (!failed) {
        result.plan.output_crc = crc32(0, surface, bytes);
        result.plan.source_crc = crc32(0, source, bytes);
    }
    result.close_result = (uint32_t)ss_g2d_close(&result.closed);
    result.status = failed ? G2D_ROTATE_RUN_FAILED :
                    (int)result.close_result == 1 ? G2D_ROTATE_DONE : G2D_ROTATE_CLOSE_FAILED;
    if (!failed) (void)ss_g2d_fault(&result.fault_step, &result.fault_value);
    if ((int)result.close_result != 1) goto finish;
release:
    if (source) result.source_release = ss_memory_release(source);
    if (surface) result.output_release = ss_memory_release(surface);
finish:
    ss_finish(&result, sizeof(result));
}
