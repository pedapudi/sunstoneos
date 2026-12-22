/* Deinterlacer check: build small synthetic interlaced NV12 pictures in memory, run them through the DI301 service
 * (include/sunstone_deinterlace.h) and report the outputs with the engine's times.
 *
 * Four runs at 640 x 480:
 *  0. WEAVE of an interleaved frame: the output equals the frame (the board's earlier WEAVE probe found exactly that).
 *  1. WEAVE of the same picture held as two separate field buffers, each with its own 640-byte pitch: the output
 *     equals the interleaved frame again, which checks the field addressing.
 *  2. MOTION of frame A with frame B next, from a zero motion history (RESTART).
 *  3. MOTION of frame B with frame A next, reading run 2's history.
 * The frames share a still background; a bright bar moves 20 pixels between the fields of a frame and 40 between
 * frames, so a weave combs it. For the MOTION runs the report gives the output's digest, how many bytes outside the
 * bar's rows differ from the woven frame and each row's count; docs/os-device-services.md (DI301) records what the
 * board showed. Inputs and output are in separate memory, so the engine reads the inputs through a read-only mapping. */
#include "sunstone_app.h"
#include "sunstone_deinterlace.h"
#include <string.h>

void deinterlace_check_main(void);
void deinterlace_check_init(void);

#define W 640u
#define H 480u
#define LUMA (W*H)
#define FRAME (LUMA*3u/2u)
#define RUNS 4u
/* The bar's rows, and the rows a weave or an interpolation can change around them (two rows of margin each side). */
#define BAR_TOP 200u
#define BAR_BOTTOM 280u
#define STILL(y) ((y)+2u<BAR_TOP||(y)>=BAR_BOTTOM+2u)

struct report {
    uint64_t magic;                       /* "DEINTERL" */
    int32_t open_status, close_status;
    int32_t run_status[RUNS];
    struct ss_deinterlace_done done[RUNS];
    struct ss_deinterlace_info info;
    uint32_t differing[RUNS];             /* runs 0, 1: bytes != the frame; runs 2, 3: still-area bytes != the frame */
    uint64_t digest[RUNS];                /* FNV-1a 64 of the output frame */
    uint64_t open_ticks, run_ticks[RUNS], close_ticks;
    uint16_t rows[2][H + H / 2u];         /* runs 2, 3: bytes != the frame in each luma row, then each chroma row */
};
static struct report report;
const uint32_t ss_result_bytes = sizeof(struct report);

/* The picture at frame k: a still luma and chroma ramp, with the bar 40 pixels further right each frame and 20 more
 * in the bottom field, which is captured later. */
static uint8_t luma(unsigned k, unsigned x, unsigned y)
{
    const unsigned left = 100u + 40u * k + (y & 1u) * 20u;
    if (y >= BAR_TOP && y < BAR_BOTTOM && x >= left && x < left + 64u) return 235u;
    return (uint8_t)(16u + ((x + 3u * y) % 200u));
}
static void build(uint8_t *f, unsigned k)
{
    for (unsigned y = 0; y < H; ++y)
        for (unsigned x = 0; x < W; ++x) f[y * W + x] = luma(k, x, y);
    for (unsigned y = 0; y < H / 2u; ++y)
        for (unsigned x = 0; x < W; ++x) f[LUMA + y * W + x] = (uint8_t)(64u + ((x * 5u + y * 7u + (x & 1u) * 50u) % 128u));
}
static uint64_t fnv(const uint8_t *p, size_t n)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * UINT64_C(0x100000001b3);
    return h;
}
static uint32_t differing(const uint8_t *out, const uint8_t *frame, int still_only, uint16_t *rows)
{
    uint32_t n = 0;
    for (unsigned y = 0; y < H + H / 2u; ++y) {
        unsigned d = 0;
        for (unsigned x = 0; x < W; ++x) d += out[y * W + x] != frame[y * W + x];
        if (rows) rows[y] = (uint16_t)d;
        if (!still_only || STILL(y < H ? y : 2u * (y - H))) n += d;
    }
    return n;
}

void deinterlace_check_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
    ss_progress_window(2000000);
}
void deinterlace_check_main(void)
{
    report.magic = UINT64_C(0x4c5245544e494544);
    void *in = 0, *out = 0;
    if (ss_memory_acquire(3u * FRAME, SS_MEMORY_READ | SS_MEMORY_WRITE, &in) != SS_MEMORY_OK ||
        ss_memory_acquire(FRAME, SS_MEMORY_READ | SS_MEMORY_WRITE, &out) != SS_MEMORY_OK)
        ss_fail_value(0xd1, 0);
    uint8_t *a = in, *b = a + FRAME, *top = b + FRAME, *bottom = top + FRAME / 2u, *o = out;
    build(a, 0);
    build(b, 1);
    /* Frame A's fields as separate buffers: luma rows then chroma rows of each. */
    for (unsigned y = 0; y < H / 2u; ++y) {
        memcpy(top + y * W, a + 2u * y * W, W);
        memcpy(bottom + y * W, a + (2u * y + 1u) * W, W);
    }
    for (unsigned y = 0; y < H / 4u; ++y) {
        memcpy(top + LUMA / 2u + y * W, a + LUMA + 2u * y * W, W);
        memcpy(bottom + LUMA / 2u + y * W, a + LUMA + (2u * y + 1u) * W, W);
    }
    const uint64_t A = (uintptr_t)a, B = (uintptr_t)b;
    struct ss_deinterlace_job job[RUNS];
    for (unsigned r = 0; r < RUNS; ++r)
        job[r] = (struct ss_deinterlace_job){.method = r < 2 ? SS_DEINTERLACE_WEAVE : SS_DEINTERLACE_MOTION,
            .flags = r == 2 ? SS_DEINTERLACE_RESTART : 0, .width = W, .height = H,
            .out_y = (uintptr_t)o, .out_uv = (uintptr_t)o + LUMA, .out_stride = W, .out_chroma_stride = W};
    job[0].picture = ss_deinterlace_interleaved(A, A + LUMA, W);
    job[1].picture = (struct ss_deinterlace_picture){(uintptr_t)top, (uintptr_t)top + LUMA / 2u, (uintptr_t)bottom,
                                                     (uintptr_t)bottom + LUMA / 2u, W, W};
    job[2].picture = ss_deinterlace_interleaved(A, A + LUMA, W);
    job[2].next = ss_deinterlace_interleaved(B, B + LUMA, W);
    job[3].picture = ss_deinterlace_interleaved(B, B + LUMA, W);
    job[3].next = ss_deinterlace_interleaved(A, A + LUMA, W);

    uint64_t t = ss_counter_ticks();
    report.open_status = ss_deinterlace_open();
    report.open_ticks = ss_counter_ticks() - t;
    for (unsigned r = 0; r < RUNS && report.open_status == 1; ++r) {
        memset(o, 0, FRAME);
        t = ss_counter_ticks();
        report.run_status[r] = ss_deinterlace_run(&job[r], &report.done[r]);
        report.run_ticks[r] = ss_counter_ticks() - t;
        if (report.run_status[r] != 1) break;  /* DI301 may still own the output until close. */
        report.digest[r] = fnv(o, FRAME);
        report.differing[r] = differing(o, r == 3 ? b : a, r >= 2, r >= 2 ? report.rows[r - 2u] : 0);
        ss_progress();
    }
    (void)ss_deinterlace_info(&report.info);
    t = ss_counter_ticks();
    report.close_status = ss_deinterlace_close();
    report.close_ticks = ss_counter_ticks() - t;
    int ok = report.open_status == 1 && report.close_status == 1;
    for (unsigned r = 0; r < RUNS; ++r) ok = ok && report.run_status[r] == 1;
    if (!ok || report.differing[0] || report.differing[1])
        ss_fail_value(0xd2, report.info.fault | report.info.fault_detail << 8);
    ss_finish(&report, sizeof(report));
}
